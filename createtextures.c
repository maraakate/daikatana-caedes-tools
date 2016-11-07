/*
 *
 *
 * (C) 2016 Daniel Gibson
 *
 * LICENSE
 *   This software is dual-licensed to the public domain and under the following
 *   license: you are granted a perpetual, irrevocable license to copy, modify,
 *   publish, and distribute this file as you see fit.
 */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
// make sure standard libc's malloc/realloc/free is used
#define STBI_MALLOC malloc
#define STBI_REALLOC realloc
#define STBI_FREE free
#include "stb_image.h"

#define eprintf(...) fprintf(stderr, __VA_ARGS__)

typedef struct
{
	unsigned char* data;
	int32_t len; // length in bytes
} DGWAL_Buffer;

typedef struct
{
	unsigned char r;
	unsigned char g;
	unsigned char b;
} DGWAL_RGB;

typedef struct
{
	int32_t width;
	int32_t height;
	int32_t paletteSize;
	DGWAL_RGB palette[256];
	DGWAL_Buffer imgData;
} DGWAL_IndexedBitmap;

typedef struct {
	DGWAL_Buffer buf;
	int w;
	int h;
	int format; // 3: RGB, 4: RGBA
} DGWAL__Image;

typedef struct {
	size_t len;
	int type; // -1: not found/error; 0: dir; 1: file
} DGWAL__stat;

// crossplatform-stat() abstraction
static DGWAL__stat
DGWAL__StatPath(const char* path)
{
	DGWAL__stat ret = {0, -1};
	
#ifdef _WIN32

	struct _stat buf;
	if(_stat(path, &buf) == 0)
	{
		if(buf.st_mode & _S_IFDIR)  ret.type = 0;
		else if(buf.st_mode & _S_IFREG)
		{
			ret.type = 1;
			ret.len = buf.st_size;
		}
		else  ret.type = -1;
	}

#else // hopefully something unixy

	struct stat buf;
	if(stat(path, &buf) == 0)
	{
		switch(buf.st_mode & S_IFMT)
		{
		case S_IFDIR:
			ret.type = 0;
			break;
		
		case S_IFREG:
			ret.type = 1;
			ret.len = buf.st_size;
			break;
		
		case S_IFLNK: // TODO: handle symlink by following it?
			// fall-through for now
		default:
			ret.type = -1;
		}
	}

#endif

	return ret;
}

// returns -1 on error
static int
DGWAL__GetFileLength(const char* path)
{
	DGWAL__stat stat = DGWAL__StatPath(path);

	return (stat.type == 1) ? stat.len : -1;
}

// Buffer.len is < 0 on error
static DGWAL_Buffer
DGWAL_LoadFile(const char* path)
{
	DGWAL_Buffer ret = {NULL, -1};
	FILE* f = fopen(path, "rb");
	if(f == NULL)
	{
		eprintf("Couldn't open '%s'!\n", path);
		return ret;
	}

	int size = DGWAL__GetFileLength(path);
	if(size == -1)
	{
		eprintf("Couldn't get filesize of '%s', does it exist, is it a file?\n", path);
		return ret;
	}
	if(size == 0)
	{
		ret.len = 0;
		return ret;
	}

	unsigned char* buf = (unsigned char*)malloc(size);
	if(buf == NULL)
	{
		eprintf("Couldn't allocate %d bytes of data - Out of Memory?!\n", size);
		return ret;
	}
	if(fread(buf, size, 1, f) != 1)
	{
		eprintf("Error reading from '%s'!\n", path);
		return ret;
	}
	ret.data = buf;
	ret.len = size;
	return ret;
}

void DGWAL_FreeBuffer(DGWAL_Buffer* b)
{
	free(b->data);
	b->data = NULL;
	b->len = 0;
}

static DGWAL__Image
DGWAL__LoadImage(const char* fileName)
{
	DGWAL__Image ret = {0};
	int width, height, bytesPerPixel;
	unsigned char* pixeldata = stbi_load(fileName, &width, &height, &bytesPerPixel, 4);
	
	if(pixeldata != NULL)
	{
		ret.buf.data = pixeldata;
		ret.buf.len = width*height*4;
		ret.w = width;
		ret.h = height;
		ret.format = 4;
	}
	
	return ret;
}


// generating a palette, based on Jon Olick's public domain jo_gif.cpp
// which uses/is based on the NeuQuant algorithm
// http://www.jonolick.com/home/gif-writer (jo_gif_quantize())
// enhanced (split into several functions) to train it with multiple images

typedef struct {
	int network[256][3];
	int bias[256];
	int freq[256];
	int numColors;
	int origSample;
} DGWAL__NeuQuantCtx;

// I think numColors must be <= 256
static void DGWAL__NeuQuantInit(int sample, int numColors, DGWAL__NeuQuantCtx* ctx)
{
	// defs for freq and bias
	const int intbiasshift = 16; /* bias for fractions */
	const int intbias = (((int) 1) << intbiasshift);
	
	assert(numColors > 0 && numColors <= 256 && "numColors should be > 0 and <= 256!");

	sample = sample < 1 ? 1 : sample > 30 ? 30 : sample;
	
	memset(ctx, 0, sizeof(*ctx));
	for(int i = 0; i < numColors; ++i) {
		// Put nurons evenly through the luminance spectrum.
		ctx->network[i][0] = ctx->network[i][1] = ctx->network[i][2] = (i << 12) / numColors;
		ctx->freq[i] = intbias / numColors; 
	}
	ctx->numColors = numColors;
	ctx->origSample = sample;
}

static void DGWAL__NeuQuantTrain(unsigned char *rgba, int rgbaSize, DGWAL__NeuQuantCtx* ctx)
{
	// defs for freq and bias
	const int intbiasshift = 16; /* bias for fractions */
	const int intbias = (((int) 1) << intbiasshift);
	const int gammashift = 10; /* gamma = 1024 */
	const int betashift = 10;
	const int beta = (intbias >> betashift); /* beta = 1/1024 */
	const int betagamma = (intbias << (gammashift - betashift));

	// defs for decreasing radius factor
	const int radiusbiasshift = 6; /* at 32.0 biased by 6 bits */
	const int radiusbias = (((int) 1) << radiusbiasshift);
	const int radiusdec = 30; /* factor of 1/30 each cycle */

	// defs for decreasing alpha factor
	const int alphabiasshift = 10; /* alpha starts at 1.0 */
	const int initalpha = (((int) 1) << alphabiasshift);

	// radbias and alpharadbias used for radpower calculation
	const int radbiasshift = 8;
	const int radbias = (((int) 1) << radbiasshift);
	const int alpharadbshift = (alphabiasshift + radbiasshift);
	const int alpharadbias = (((int) 1) << alpharadbshift);
	
	// for performance reasons (and so I don't have to touch too much code :P)
	// make local copies of the things from ctx
	const int numColors = ctx->numColors;
	int sample = ctx->origSample;
	int network[256][3];
	int bias[256], freq[256];
	memcpy(network, ctx->network, sizeof(network));
	memcpy(bias, ctx->bias, sizeof(bias));
	memcpy(freq, ctx->freq, sizeof(freq));
	
	// Learn
	{
		const int primes[5] = {499, 491, 487, 503};
		int step = 4;
		for(int i = 0; i < 4; ++i) {
			if(rgbaSize > primes[i] * 4 && (rgbaSize % primes[i])) { // TODO/Error? primes[i]*4?
				step = primes[i] * 4;
			}
		}
		sample = step == 4 ? 1 : sample;

		int alphadec = 30 + ((sample - 1) / 3);
		int samplepixels = rgbaSize / (4 * sample);
		int delta = samplepixels / 100;
		int alpha = initalpha;
		delta = delta == 0 ? 1 : delta;

		int radius = (numColors >> 3) * radiusbias;
		int rad = radius >> radiusbiasshift;
		rad = rad <= 1 ? 0 : rad;
		int radSq = rad*rad;
		int radpower[32];
		for (int i = 0; i < rad; i++) {
			radpower[i] = alpha * (((radSq - i * i) * radbias) / radSq);
		}

		// Randomly walk through the pixels and relax neurons to the "optimal" target.
		for(int i = 0, pix = 0; i < samplepixels;) {
			int r = rgba[pix + 0] << 4;
			int g = rgba[pix + 1] << 4;
			int b = rgba[pix + 2] << 4;
			int j = -1;
			{
				// finds closest neuron (min dist) and updates freq 
				// finds best neuron (min dist-bias) and returns position 
				// for frequently chosen neurons, freq[k] is high and bias[k] is negative 
				// bias[k] = gamma*((1/numColors)-freq[k]) 

				int bestd = 0x7FFFFFFF, bestbiasd = 0x7FFFFFFF, bestpos = -1;
				for (int k = 0; k < numColors; k++) {
					int *n = network[k];
					int dist = abs(n[0] - r) + abs(n[1] - g) + abs(n[2] - b);
					if (dist < bestd) {
						bestd = dist;
						bestpos = k;
					}
					int biasdist = dist - ((bias[k]) >> (intbiasshift - 4));
					if (biasdist < bestbiasd) {
						bestbiasd = biasdist;
						j = k;
					}
					int betafreq = freq[k] >> betashift;
					freq[k] -= betafreq;
					bias[k] += betafreq << gammashift;
				}
				freq[bestpos] += beta;
				bias[bestpos] -= betagamma;
			}

			// Move neuron j towards biased (b,g,r) by factor alpha
			network[j][0] -= (network[j][0] - r) * alpha / initalpha;
			network[j][1] -= (network[j][1] - g) * alpha / initalpha;
			network[j][2] -= (network[j][2] - b) * alpha / initalpha;
			if (rad != 0) {
				// Move adjacent neurons by precomputed alpha*(1-((i-j)^2/[r]^2)) in radpower[|i-j|]
				int lo = j - rad;
				lo = lo < -1 ? -1 : lo;
				int hi = j + rad;
				hi = hi > numColors ? numColors : hi;
				for(int jj = j+1, m=1; jj < hi; ++jj) {
					int a = radpower[m++];
					network[jj][0] -= (network[jj][0] - r) * a / alpharadbias;
					network[jj][1] -= (network[jj][1] - g) * a / alpharadbias;
					network[jj][2] -= (network[jj][2] - b) * a / alpharadbias;
				}
				for(int k = j-1, m=1; k > lo; --k) {
					int a = radpower[m++];
					network[k][0] -= (network[k][0] - r) * a / alpharadbias;
					network[k][1] -= (network[k][1] - g) * a / alpharadbias;
					network[k][2] -= (network[k][2] - b) * a / alpharadbias;
				}
			}

			pix += step;
			pix = pix >= rgbaSize ? pix - rgbaSize : pix;

			// every 1% of the image, move less over the following iterations.
			if(++i % delta == 0) {
				alpha -= alpha / alphadec;
				radius -= radius / radiusdec;
				rad = radius >> radiusbiasshift;
				rad = rad <= 1 ? 0 : rad;
				radSq = rad*rad;
				for (j = 0; j < rad; j++) {
					radpower[j] = alpha * ((radSq - j * j) * radbias / radSq);
				}
			}
		}
	}
	
	// save updated (trained) data in ctx
	memcpy(ctx->network, network, sizeof(network));
	memcpy(ctx->bias, bias, sizeof(bias));
	memcpy(ctx->freq, freq, sizeof(freq));
}

// call this when you're done training to get the final palette
// palette must be an array that can hold ctx->numColors elements
static void DGWAL__NeuQuantGetMap(const DGWAL__NeuQuantCtx* ctx, DGWAL_RGB* palette)
{
	int numColors = ctx->numColors;
	// Unbias network to give byte values 0..255
	for(int i = 0; i < numColors; i++)
	{
		// FIXME: was >>= instead of >> - that doesn't make much sense, right?
		DGWAL_RGB rgb = { ctx->network[i][0] >> 4, ctx->network[i][1] >> 4, ctx->network[i][2] >> 4 };
		palette[i] = rgb;
	}
}

// create a color palette optimized for the file(s) at path
// path can be a single image file or a directory containing image files.
DGWAL_IndexedBitmap
DGWAL_CreatePalette(const char* path)
{
	DGWAL_IndexedBitmap ret = {0};
	DGWAL__NeuQuantCtx ctx;
	
	DGWAL__stat pathStat = DGWAL__StatPath(path);
	if(pathStat.type == -1)
	{
		eprintf("Couldn't find path '%s'\n", path);
		return ret;
	}
	
	const int sample = 4; // TODO: what's a good value? make it configurable?
	
	if(pathStat.type == 1)
	{
		// just one file
		DGWAL__Image img = DGWAL__LoadImage(path);
		if(img.buf.data == NULL)
		{
			eprintf("Failed to load '%s' as image!\n", path);
			return ret;
		}
		
		DGWAL__NeuQuantInit(sample, 255, &ctx);
		DGWAL__NeuQuantTrain(img.buf.data, img.buf.len, &ctx);
		DGWAL__NeuQuantGetMap(&ctx, ret.palette);
		DGWAL_FreeBuffer(&img.buf);
	}
	else // a whole directory
	{
		struct dirent* entry = NULL;
		DIR* basedir = opendir(path);
		if(basedir == NULL)
		{
			eprintf("Failed to open directory '%s'!\n", path);
			return ret;
		}
		
		unsigned char* concatPalettes = (unsigned char*)malloc(1100*4); // also RGBA instead RGB
		size_t concatPalettesSize = 0;

		for(entry = readdir(basedir); entry != NULL; entry = readdir(basedir))
		{
			if(entry->d_type == DT_REG && strcasecmp(entry->d_name, "colormap.bmp") != 0)
			{
				char fullPath[PATH_MAX];
				snprintf(fullPath, PATH_MAX, "%s/%s", path, entry->d_name);
				DGWAL__Image img = DGWAL__LoadImage(fullPath);
				if(img.buf.data != NULL)
				{
					unsigned char* cur = NULL;
					DGWAL__NeuQuantInit(sample, 255, &ctx);
					DGWAL__NeuQuantTrain(img.buf.data, img.buf.len, &ctx);
					DGWAL__NeuQuantGetMap(&ctx, ret.palette);
					DGWAL_FreeBuffer(&img.buf);

					concatPalettes = realloc(concatPalettes, concatPalettesSize+255*4);
					cur = concatPalettes+concatPalettesSize;
					concatPalettesSize += 255*4;

					for(int i=0; i<255; ++i)
					{
						*cur++ = ret.palette[i].r;
						*cur++ = ret.palette[i].g;
						*cur++ = ret.palette[i].b;
						*cur++ = 255;
					}
				}
			}
		}

		closedir(basedir);

		DGWAL__NeuQuantInit(sample, 255, &ctx);
		DGWAL__NeuQuantTrain(concatPalettes, concatPalettesSize, &ctx);
		DGWAL__NeuQuantGetMap(&ctx, ret.palette);
		free(concatPalettes);
	}
	

	// the last entry is for transparent pixels
	ret.palette[255].r = 255;
	ret.palette[255].g = 0;
	ret.palette[255].b = 255;
	
	ret.paletteSize = 256;
	
	// TODO: generate one row of pixels?
	
	return ret;
}

// write a 16bit int to file in little endian order
// (as needed by .bmp and .wal)
static void DGWAL__WriteInt16LE(FILE* f, uint16_t v)
{
	unsigned char buf[2] = { v & 255, (v >> 8) & 255 };
	fwrite(buf, 2, 1, f);
}

// write a 32bit int to file in little endian order
// (as needed by .bmp and .wal)
static void DGWAL__WriteInt32LE(FILE* f, uint32_t v)
{
	unsigned char buf[4] = { 
		        v & 255, 
		(v >>  8) & 255,
		(v >> 16) & 255,
		(v >> 24) & 255
	};
	fwrite(buf, 4, 1, f);
}

static int DGWAL__GetInt16LE(const unsigned char* data)
{
	return data[0] + ((int)data[1] << 8);
}

static int32_t DGWAL__GetInt32LE(const unsigned char* data)
{
	uint32_t x = DGWAL__GetInt16LE(data);
	uint32_t y = DGWAL__GetInt16LE(data+2);
	return x | (y << 16);
}

// writes an 8bit colormapped BMP v3 containing the given palette
// and one row of pixels (each color once)
bool DGWAL_WriteColormapBMP(const DGWAL_IndexedBitmap* palette, const char* path)
{
	size_t pathLen = strlen(path);
	FILE* f = NULL;
	uint32_t fileSize = 0;
	uint32_t dataOffset = 0;
	int paletteSize = palette->paletteSize;
	// we're gonna write one pixel of each color. just for fun.
	int pixelSize = (4*(paletteSize+3))/4; // rounded to next multiple of 4
	unsigned char pixelData[256] = {0};
	
	if(pathLen < 4 || strcmp(path+pathLen-4, ".bmp") != 0)
	{
		eprintf("The colormap path must end with '.bmp'!\n");
		return false;
	}
	f = fopen(path, "wb");
	
	if(f == NULL)
	{
		eprintf("Creating '%s' failed: %s\n", path, strerror(errno));
		return false;
	}
	
	dataOffset = 54 + paletteSize*4; // size of both headers + colormap
	
	fileSize = dataOffset + pixelSize;
	
	// **** write the "Bitmap file header" ****
	
	fwrite("BM", 2, 1, f); // new offset: 2
	
	DGWAL__WriteInt32LE(f, fileSize);
	
	fwrite("\0\0\0\0", 4, 1, f); // 4 bytes of reserved/app specific garbage
	
	DGWAL__WriteInt32LE(f, dataOffset); // offset of pixeldata in the file
	
	// offset in file is now 14
	
	// **** Now write the Bitmap Info Header (DIB) ****
	// (BITMAPINFOHEADER v3 as found in Win NT and 3.1.x and later; size 40bytes)
	
	DGWAL__WriteInt32LE(f, 40); // size of this header; offset is now 18
	DGWAL__WriteInt32LE(f, paletteSize); // width in pixels;
	DGWAL__WriteInt32LE(f, 1); // height in pixels;
	DGWAL__WriteInt16LE(f, 1); // number of color planes
	DGWAL__WriteInt16LE(f, 8); // bits per pixel
	DGWAL__WriteInt32LE(f, 0); // compression method (none); offset is now 34
	DGWAL__WriteInt32LE(f, pixelSize); // size of raw bitmap data in bytes
	DGWAL__WriteInt32LE(f, 1000); // horizontal resolution (pixel/meter)
	DGWAL__WriteInt32LE(f, 1000); // vertical resolution (pixel/meter)
	DGWAL__WriteInt32LE(f, paletteSize); // number of colors in palette
	DGWAL__WriteInt32LE(f, 0); // number of important colors (0 means: all are)
	
	// offset is now 54
	
	// **** now write the palette (color table) ****
	
	for(int i=0; i<paletteSize; ++i)
	{
		// 4 bytes per entry: B, G, R, dummy
		DGWAL_RGB rgb = palette->palette[i];
		unsigned char entry[4] = { rgb.b, rgb.g, rgb.r, 0 };
		fwrite(entry, 4, 1, f);
		pixelData[i] = i;
	}
	
	// offset is now 54 + paletteSize*4
	
	// **** write pixeldata (one row of pixels, each color once) ****
	
	fwrite(pixelData, pixelSize, 1, f);
	
	fclose(f);
	return true;
}

// read the palette from colormap.bmp at given path.
// does not read the image data itself.
DGWAL_IndexedBitmap
DGWAL_LoadColormapBMP(const char* path)
{
	DGWAL_IndexedBitmap ret = {0};
	DGWAL__stat pathStat = DGWAL__StatPath(path);
	DGWAL_Buffer bmp;
	char fullPath[PATH_MAX];
	if(pathStat.type == -1)
	{
		eprintf("Couldn't find path '%s'\n", path);
		return ret;
	}
	if(pathStat.type == 0) // directory
	{
		snprintf(fullPath, PATH_MAX, "%s/colormap.bmp", path);
		path = fullPath;
	}
	
	bmp = DGWAL_LoadFile(path);
	
	if(bmp.len < 0)  return ret; // file not found/can't open
	
	if(bmp.len < 54) // that's the size of the two BMP headers always present
	{
		eprintf("Too small for a valid bitmap!\n");
		goto end;
	}
	else
	{
		const unsigned char* d = bmp.data;
		if(d[0] != 'B' || d[1] != 'M')
		{
			eprintf("invalid BMP file!\n");
			goto end;
		}
		int bmpInfoHdrSize = DGWAL__GetInt32LE(d+14);

		// there are several bmp versions with different header sizes, but all with
		// size>40 should be compatible for our purposes
		// TODO: bmpInfoHdrSize == 12 for BMP v2 headers, which need different treatment
		if(bmpInfoHdrSize != 40 && bmpInfoHdrSize != 64 && bmpInfoHdrSize != 52 && bmpInfoHdrSize != 56 && bmpInfoHdrSize != 108 && bmpInfoHdrSize != 124)
		{
			eprintf("BMP header malformed, size %d!\n", bmpInfoHdrSize);
			goto end;
		}

		int compression = DGWAL__GetInt32LE(d+30);
		if(DGWAL__GetInt16LE(d+28) != 8 // bpp must be 8 (indexed with 8bit indices)
		   || (compression != 0 && compression != 1)) // must be uncompressed or 8bit RLE compressed
		{
			eprintf("Invalid Bitmap - Only uncompressed, paletted (indexed) 8bit BMPs are supported!\n");
			goto end;
		}
		ret.paletteSize = DGWAL__GetInt32LE(d+46);
		if(ret.paletteSize == 0) ret.paletteSize = 256;

		if(bmp.len < 54+ret.paletteSize*4)
		{
			eprintf("Too small for a valid bitmap with a palette with %d entries!\n", ret.paletteSize);
			ret.paletteSize = -1;
			goto end;
		}

		const unsigned char* paletteCur = d+14+bmpInfoHdrSize;
		for(int i=0; i<ret.paletteSize; ++i)
		{
			DGWAL_RGB rgb;
			rgb.r = paletteCur[2];
			rgb.g = paletteCur[1];
			rgb.b = paletteCur[0];
			ret.palette[i] = rgb;
			paletteCur += 4; // each entry has 4 bytes, the last one is ignored
		}

		// zero out unused palette entries (if any)
		for(int i=ret.paletteSize; i<256; ++i)
		{
			DGWAL_RGB z = {0,0,0};
			ret.palette[i] = z;
		}
	}
	
end:
	DGWAL_FreeBuffer(&bmp);
	return ret;
}


bool DGWAL_CreateAndWriteColormap(const char* inputPath, const char* outputDir)
{
	DGWAL_IndexedBitmap pal = DGWAL_CreatePalette(inputPath);
	if(pal.paletteSize <= 0)
	{
		return false;
	}
	
	char outPath[PATH_MAX];
	snprintf(outPath, PATH_MAX, "%s/colormap.bmp", outputDir);
	
	return DGWAL_WriteColormapBMP(&pal, outPath);
}

static int DGWAL__ClampInt(int val, int min, int max)
{
	return val < min ? min : val > max ? max : val;
}

unsigned char* DGWAL__ShrinkImage(const unsigned char* rgba, int newW, int newH)
{
	unsigned char* ret = (unsigned char*)malloc(newW*newH*4);
	unsigned char* cur = ret;
	int curRowOffset = 0;
	int nextRowOffset = 0;
	for(int y = 0; y < newH; ++y)
	{
		curRowOffset = nextRowOffset;
		nextRowOffset += newW*2*4;

		for(int x = 0; x < newW; ++x)
		{
			int curColOffset = x*2*4;
			// the 4 pixels to be interpolated into one
			const unsigned char* rgbas[4] = {
				rgba+curRowOffset+curColOffset,
				rgba+curRowOffset+curColOffset+4,
				rgba+nextRowOffset+curColOffset,
				rgba+nextRowOffset+curColOffset+4,
			};
			
			for(int i=0; i<4; ++i)
			{
				// the sum of channel i values of the 4 pixels
				int sum = rgbas[0][i] + rgbas[1][i] + rgbas[2][i] + rgbas[3][i];
				*cur = DGWAL__ClampInt(sum/4, 0, 255);
				++cur;
			}
		}
	}
	return ret;
}

DGWAL_IndexedBitmap DGWAL_PalettizeImageDithered(const DGWAL_IndexedBitmap* palette, const unsigned char* rgba, int width, int height)
{
	DGWAL_IndexedBitmap ret = {0};
	int size = width*height;
	unsigned char* indexedPixels = (unsigned char *)malloc(size);
	// TODO: is translucent one always the last one or always 255 (even if palette smaller)?
	// TODO: are there even palettes with <256 entries?
	const unsigned char translucentIdx = palette->paletteSize - 1;

	memcpy(ret.palette, palette->palette, sizeof(ret.palette));
	ret.paletteSize = palette->paletteSize;
	
	// I borrowed the following code from jo_gif.cpp. it does Floyd-Steinberg dithering.
	// I enhanced it a bit to support translucency (probably that part is crap :P)
	{
		unsigned char *ditheredPixels = (unsigned char*)malloc(size*4);
		memcpy(ditheredPixels, rgba, size*4);
		for(int k = 0; k < size*4; k+=4) {
			int rgb[3] = { ditheredPixels[k+0], ditheredPixels[k+1], ditheredPixels[k+2] };
			if(ditheredPixels[k+3] < 128)
			{
				// make this one translucent
				indexedPixels[k/4] = translucentIdx;
				// TODO: change ditheredPixels for this pixel somehow?
				// TODO: or multiply ditheredPixels with alpha before any dithering,
				//       ignore it during dithering, and only after dithering set all
				//       indexedPixels with low alpha to translucentIdx?
			}
			else
			{
				int bestd = 0x7FFFFFFF, best = -1;
				// TODO: exhaustive search. do something better.
				//       maybe some kind of kd-tree like ginsweater gif.h does?
				for(int i = 0; i < ret.paletteSize; ++i) {
					int bb = ret.palette[i].r - rgb[0];
					int gg = ret.palette[i].g - rgb[1];
					int rr = ret.palette[i].b - rgb[2];
					int d = bb*bb + gg*gg + rr*rr;
					if(d < bestd) {
						bestd = d;
						best = i;
					}
				}
				indexedPixels[k/4] = best;
				int diff[3] = {
						ditheredPixels[k+0] - ret.palette[indexedPixels[k/4]].r,
						ditheredPixels[k+1] - ret.palette[indexedPixels[k/4]].g,
						ditheredPixels[k+2] - ret.palette[indexedPixels[k/4]].b
				};
				// Floyd-Steinberg Error Diffusion
				// TODO: Use something better -- http://caca.zoy.org/study/part3.html
				if(k+4 < size*4) {
					ditheredPixels[k+4+0] = (unsigned char)DGWAL__ClampInt(ditheredPixels[k+4+0]+(diff[0]*7/16), 0, 255);
					ditheredPixels[k+4+1] = (unsigned char)DGWAL__ClampInt(ditheredPixels[k+4+1]+(diff[1]*7/16), 0, 255);
					ditheredPixels[k+4+2] = (unsigned char)DGWAL__ClampInt(ditheredPixels[k+4+2]+(diff[2]*7/16), 0, 255);
				}
				if(k+width*4+4 < size*4) {
					for(int i = 0; i < 3; ++i) {
						ditheredPixels[k-4+width*4+i] = (unsigned char)DGWAL__ClampInt(ditheredPixels[k-4+width*4+i]+(diff[i]*3/16), 0, 255);
						ditheredPixels[k+width*4+i] = (unsigned char)DGWAL__ClampInt(ditheredPixels[k+width*4+i]+(diff[i]*5/16), 0, 255);
						ditheredPixels[k+width*4+4+i] = (unsigned char)DGWAL__ClampInt(ditheredPixels[k+width*4+4+i]+(diff[i]*1/16), 0, 255);
					}
				}
			}
		}
		free(ditheredPixels);
	}
	
	ret.height = height;
	ret.width = width;
	ret.imgData.data = indexedPixels;
	ret.imgData.len = size;
	return ret;
}

DGWAL_IndexedBitmap DGWAL_PalettizeImageUndithered(const DGWAL_IndexedBitmap* palette, const unsigned char* rgba, int width, int height)
{
	DGWAL_IndexedBitmap ret = {0};
	int size = width*height;
	unsigned char* indexedPixels = (unsigned char *)malloc(size);
	// TODO: is translucent one always the last one or always 255 (even if palette smaller)?
	// TODO: are there even palettes with <256 entries?
	const unsigned char translucentIdx = palette->paletteSize - 1;

	memcpy(ret.palette, palette->palette, sizeof(ret.palette));
	ret.paletteSize = palette->paletteSize;

	for(int k = 0; k < size*4; k+=4) {
		int rgb[3] = { rgba[k+0], rgba[k+1], rgba[k+2] };
		if(rgba[k+3] < 128)
		{
			// make this one translucent
			indexedPixels[k/4] = translucentIdx;
		}
		else
		{
			int bestd = 0x7FFFFFFF, best = -1;
			// TODO: exhaustive search. do something better.
			//       maybe some kind of kd-tree like ginsweater gif.h does?
			for(int i = 0; i < ret.paletteSize; ++i) {
				int bb = ret.palette[i].r - rgb[0];
				int gg = ret.palette[i].g - rgb[1];
				int rr = ret.palette[i].b - rgb[2];
				int d = bb*bb + gg*gg + rr*rr;
				if(d < bestd) {
					bestd = d;
					best = i;
				}
			}
			indexedPixels[k/4] = best;
		}
	}

	ret.height = height;
	ret.width = width;
	ret.imgData.data = indexedPixels;
	ret.imgData.len = size;
	return ret;
}

#define DGWAL_PalettizeImage DGWAL_PalettizeImageUndithered

/* Daikatana .wal header:
Offset: field
  0:	char version;    // NEW: should be 3
  1:	char padding[3]; // NEW this is just garbage, skip it
  4:	char name[32];
 36:	unsigned width, height; // size of mipmap level 0, found at offset offsets[0]
 44:	unsigned offsets[9]; // NEW 9 instead of 4 mip maps stored
 80:	char animname[32];
112:	int flags;
116:	int contents;
120:	unsigned char palette[256*3]; // NEW: 256 RGB color values
888:	int value;
=> size 892
*/
bool DGWAL_CreateWalFrom(const char* inFile, const char* outDir, const DGWAL_IndexedBitmap* palette)
{
	// TODO: a way to specify flags, contents, value, animname
	char animname[32] = {0};
	int contents = 0;
	int flags = 0;
	int value = 0;
	
	DGWAL__Image img = {0};
	int curW = 0, curH = 0;
	FILE* f = NULL;
	char fileName[32] = {0};
	char outFileName[PATH_MAX] = {0};
	const char* inFileFileOnly = NULL;
	const char* inFileExtPoint = NULL;

	DGWAL_Buffer mipMaps[9] = {0};
	int numMipMaps = 0; // including the orig size
	DGWAL_IndexedBitmap palImg;

	if(inFile == NULL || outDir == NULL || palette == NULL )  return false;
	// TODO: check if POT?
	
	inFileFileOnly = strrchr(inFile, '/');
#ifdef _WIN32
	if(inFileFileOnly == NULL)  inFileFileOnly = strrchr(inFile, '\\');
#endif

	if(inFileFileOnly == NULL)  inFileFileOnly = inFile;

	inFileExtPoint = strrchr(inFileFileOnly, '.');

	if(inFileExtPoint == NULL)
	{
		if(strlen(inFileFileOnly) > 31)
		{
			eprintf("DGWAL_CreateWalFrom(): filename '%s' is too long - must be <32chars without extension!\n", inFileFileOnly);
			return false;
		}
		strcpy(fileName, inFileFileOnly);
	}
	else
	{
		int fileNameLenNoExt = inFileExtPoint-inFileFileOnly;
		if(fileNameLenNoExt > 31)
		{
			eprintf("DGWAL_CreateWalFrom(): filename '%s' is too long - must be <32chars without extension!\n", inFileFileOnly);
			return false;
		}
		memcpy(fileName, inFileFileOnly, fileNameLenNoExt);
		fileName[fileNameLenNoExt] = '\0';
	}
	snprintf(outFileName, sizeof(outFileName), "%s/%s.wal", outDir, fileName);

	img = DGWAL__LoadImage(inFile);

	if(img.w <= 0 || img.h <= 0 || img.format != 4)
	{
		eprintf("Failed to load '%s': %s!\n", inFile, stbi_failure_reason());
		return false;
	}

	curW = img.w;
	curH = img.h;

	f = fopen(outFileName, "w");
	if(f == NULL)
	{
		eprintf("Unable to create '%s' for writing!\n", outFileName);
		DGWAL_FreeBuffer(&img.buf);
		return false;
	}

	palImg = DGWAL_PalettizeImage(palette, img.buf.data, curW, curH);
	mipMaps[0] = palImg.imgData;
	++numMipMaps;
	
	unsigned char* curPixels = img.buf.data;
	unsigned char* oldPixels = NULL;
	
	// shrink image for mipmaps, palettize them as well
	for(int i=1; i<9; ++i, ++numMipMaps)
	{
		int newW = curW/2, newH = curH/2;
		if(newW == 0 || newH == 0)  break;
		
		unsigned char* resizedData = DGWAL__ShrinkImage(curPixels, newW, newH);
		
		palImg = DGWAL_PalettizeImage(palette, resizedData, newW, newH);
		mipMaps[i] = palImg.imgData;
		
		free(oldPixels);
		oldPixels = curPixels;
		curPixels = resizedData;
		
		curW = newW;
		curH = newH;
	}
	free(curPixels);
	free(oldPixels);
	img.buf.data = NULL; // freed it above
	img.buf.len = 0;
	
	// write the wal header incl. palette
	{
		char version[4] = {3, 0, 0, 0}; // incl. padding
		int mmOffset = 892; // first one starts directly after header
		fwrite(version, 4, 1, f);
		fwrite(fileName, 32, 1, f);
		DGWAL__WriteInt32LE(f, img.w);
		DGWAL__WriteInt32LE(f, img.h);
		for(int i=0; i<9; ++i)
		{
			DGWAL__WriteInt32LE(f, mmOffset);
			// will use offset of last real mipmap for mipmaps that don't exist
			// because their width/height would be < 1
			if(i<numMipMaps-1)
			{
				mmOffset += mipMaps[i].len;
			}
		}
		fwrite(animname, 32, 1, f);
		DGWAL__WriteInt32LE(f, flags);
		DGWAL__WriteInt32LE(f, contents);

		fwrite(palette->palette, 3*256, 1, f);

		DGWAL__WriteInt32LE(f, value);
	}
	
	// write the wal mipmaps
	
	for(int i=0; i<numMipMaps; ++i)
	{
		fwrite(mipMaps[i].data, mipMaps[i].len, 1, f);

		DGWAL_FreeBuffer(&mipMaps[i]);
	}
	
	fclose(f);

	return true;
}

int main(int argc, char** argv)
{
	const char* inDir;
	const char* outDir;
	struct dirent* entry = NULL;
	DIR* basedir = NULL;
	DGWAL__stat statBuf;
	DGWAL_IndexedBitmap palette;
	int ret = 1;
	if(argc < 3)
	{
		eprintf("Usage: %s <input-dir> <output-dir>\n", argv[0]);
		return 1;
	}
	
	inDir = argv[1];
	outDir = argv[2];
	statBuf = DGWAL__StatPath(inDir);
	if(statBuf.type != 0)
	{
		eprintf("input-dir '%s' not a directory!\n", inDir);
		return 1;
	}
	statBuf = DGWAL__StatPath(outDir);
	if(statBuf.type != 0)
	{
		eprintf("output-dir '%s' not a directory!\n", outDir);
		return 1;
	}

	palette = DGWAL_LoadColormapBMP(outDir);
	if(palette.paletteSize <= 0)
	{
		if(!DGWAL_CreateAndWriteColormap(inDir, outDir)) return 1;

		palette = DGWAL_LoadColormapBMP(outDir);
		if(palette.paletteSize <= 0)
		{
			eprintf("Loading *and* creating colormap.bmp failed - giving up.\n");
			return 1;
		}
	}


	basedir = opendir(inDir);
	if(basedir == NULL)
	{
		eprintf("Failed to open directory '%s'!\n", inDir);
		return ret;
	}

	for(entry = readdir(basedir); entry != NULL; entry = readdir(basedir))
	{
		if(entry->d_type == DT_REG && strcasecmp(entry->d_name, "colormap.bmp") != 0)
		{
			char fullPath[PATH_MAX];
			snprintf(fullPath, PATH_MAX, "%s/%s", inDir, entry->d_name);
			DGWAL_CreateWalFrom(fullPath, outDir, &palette);
		}
	}

	closedir(basedir);

	ret = 0;

	return ret;
}
