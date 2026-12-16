/*ProTracker-style modules (.MOD) stored as they are in the ROM.
  Each <mod> of the program is copied out as a .mod file. The module's size comes from its
  header: 1084 bytes (31 samples) or 600 bytes (15 samples, no tag), then the patterns
  (highest pattern in the order list + 1, 64 rows x channels x 4 bytes), then the sample data.
  Modules are named song1.mod, song2.mod... like the MIDIs, and each module's samples are also
  written to WAV (8-bit unsigned, with the loop if the sample has one) in samples/songN.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "MOD.h"

/*Channels from the format tag at +1080; 0 if the tag is not a known one*/
static int MODTagChannels(const unsigned char* tag)
{
	if (memcmp(tag, "M.K.", 4) == 0 || memcmp(tag, "M!K!", 4) == 0 || memcmp(tag, "M&K!", 4) == 0 ||
		memcmp(tag, "FLT4", 4) == 0 || memcmp(tag, "N.T.", 4) == 0)
	{
		return 4;
	}
	if (memcmp(tag, "FLT8", 4) == 0 || memcmp(tag, "OKTA", 4) == 0 || memcmp(tag, "CD81", 4) == 0)
	{
		return 8;
	}
	/*"xCHN" (1-9 channels), "xxCH" (10-32 channels)*/
	if (tag[0] >= '1' && tag[0] <= '9' && memcmp(&tag[1], "CHN", 3) == 0)
	{
		return tag[0] - '0';
	}
	if (tag[0] >= '1' && tag[0] <= '3' && tag[1] >= '0' && tag[1] <= '9' && memcmp(&tag[2], "CH", 2) == 0)
	{
		return (tag[0] - '0') * 10 + (tag[1] - '0');
	}
	return 0;
}

/*Size of the module at ofs, or 0 if it does not look like one. Writes the channel and sample counts used.*/
static unsigned long MODSize(const unsigned char* d, unsigned long left, const GLMod* mod, int* chanOut, int* smpOut)
{
	int numSamples, channels, songLen, i, maxPat = 0;
	unsigned long hdrSize, size;
	const unsigned char* orders;

	if (mod->hasSamples)
	{
		numSamples = (int)mod->samples;
	}
	else
	{
		numSamples = (left >= 1084 && MODTagChannels(&d[1080]) != 0) ? 31 : 15;
	}
	if (numSamples != 15 && numSamples != 31)
	{
		printf("ERROR: samples=\"%d\": a module has 15 or 31 samples!\n", numSamples);
		return 0;
	}
	hdrSize = numSamples == 31 ? 1084 : 600;
	if (left < hdrSize)
	{
		return 0;
	}

	if (mod->hasChannels)
	{
		channels = (int)mod->channels;
	}
	else if (numSamples == 31)
	{
		channels = MODTagChannels(&d[1080]);
	}
	else
	{
		channels = 4;
	}
	if (channels == 0)
	{
		printf("ERROR: Unknown module tag \"%.4s\" (give channels=\"n\" in the XML)!\n", (const char*)&d[1080]);
		return 0;
	}

	songLen = d[20 + numSamples * 30];
	orders = &d[20 + numSamples * 30 + 2];
	if (songLen == 0 || songLen > 128)
	{
		return 0;
	}
	for (i = 0; i < 128; i++)
	{
		if (orders[i] > 127)
		{
			return 0;
		}
		if (orders[i] > maxPat)
		{
			maxPat = orders[i];
		}
	}

	size = hdrSize + (unsigned long)(maxPat + 1) * 64 * channels * 4;
	for (i = 0; i < numSamples; i++)
	{
		size += (unsigned long)ReadBE16((unsigned char*)&d[20 + i * 30 + 22]) * 2;
	}

	*chanOut = channels;
	*smpOut = numSamples;
	return size;
}

/*Write the samples of the module at d (size bytes, as written) to WAV files in folder.
  Sample header n at 20 + n * 30: name (22), length in words (BE16), finetune (low nibble,
  -8..7 eighths of a semitone), volume, loop start and loop length in words (BE16). Samples have
  no rate of their own: they are written at 8363 Hz (ProTracker's C-2), adjusted by the finetune.
  Returns the number written.*/
static int MODWriteSamples(const unsigned char* d, unsigned long size, int channels, int numSamples, const char* folder)
{
	unsigned long hdrSize = numSamples == 31 ? 1084 : 600;
	unsigned long pos;
	int i, maxPat = 0, written = 0;
	const unsigned char* orders = &d[20 + numSamples * 30 + 2];
	unsigned char* buf;

	for (i = 0; i < 128; i++)
		if (orders[i] > maxPat)
			maxPat = orders[i];
	pos = hdrSize + (unsigned long)(maxPat + 1) * 64 * channels * 4;
	_mkdir(folder);

	for (i = 0; i < numSamples; i++)
	{
		const unsigned char* h = &d[20 + i * 30];
		unsigned long len = (unsigned long)ReadBE16((unsigned char*)&h[22]) * 2;
		int fine = h[24] & 0x0F;
		unsigned long loopStart = (unsigned long)ReadBE16((unsigned char*)&h[26]) * 2;
		unsigned long loopLen = (unsigned long)ReadBE16((unsigned char*)&h[28]) * 2;
		unsigned long have, k, rate;
		int loop;
		char fileName[1300];

		if (len == 0)
			continue;
		if (pos >= size)
			break;
		have = len <= size - pos ? len : size - pos;
		if (fine > 7)
			fine -= 16;
		rate = (unsigned long)(8363.0 * pow(2.0, fine / 96.0) + 0.5);
		/*A loop of one word (2 bytes) means no loop. Some modules give the loop start in bytes:
		  if the loop runs past the end, try that*/
		loop = loopLen > 2;
		if (loop && loopStart + loopLen > have && loopStart / 2 + loopLen <= have)
			loopStart /= 2;
		if (loop && loopStart + loopLen > have)
			loop = 0;

		buf = (unsigned char*)malloc(have);
		if (buf == NULL)
			break;
		for (k = 0; k < have; k++)
			buf[k] = (unsigned char)(d[pos + k] ^ 0x80);	/*signed to unsigned*/
		snprintf(fileName, sizeof(fileName), "%s/sample%02d.wav", folder, i + 1);
		if (WriteWAV8(fileName, buf, have, rate, loop, loopStart, loopStart + loopLen - 1))
			written++;
		free(buf);
		pos += len;
	}
	return written;
}

int MODProc(const ConvContext* ctx)
{
	unsigned char* romData = ctx->romData;
	unsigned long romSize = ctx->romSize;
	const GLProgram* program = ctx->program;
	size_t i;
	int written = 0;

	for (i = 0; i < program->numMods; i++)
	{
		const GLMod* mod = &program->mods[i];
		unsigned long ofs = ROMPtrToOfs(mod->addr);
		unsigned long size;
		int channels = 0, numSamples = 0;
		char fileName[1200];
		char title[21];
		FILE* f;

		if (ofs >= romSize)
		{
			printf("ERROR: Module %u at 0x%08lX is outside the data!\n", (unsigned)(i + 1), (unsigned long)mod->addr);
			continue;
		}
		size = MODSize(&romData[ofs], romSize - ofs, mod, &channels, &numSamples);
		if (size == 0)
		{
			printf("ERROR: No module found at 0x%08lX!\n", (unsigned long)mod->addr);
			continue;
		}
		if (size > romSize - ofs)
		{
			printf("WARNING: Module at 0x%08lX runs past the end of the data by %lu bytes; the sample data is cut short.\n",
				(unsigned long)mod->addr, size - (romSize - ofs));
			size = romSize - ofs;
		}

		memcpy(title, &romData[ofs], 20);
		title[20] = '\0';
		if (mod->name != NULL)
		{
			snprintf(fileName, sizeof(fileName), "%s/%s.mod", ctx->outPath, mod->name);
		}
		else
		{
			snprintf(fileName, sizeof(fileName), "%s/song%u.mod", ctx->outPath, (unsigned)(i + 1));
		}

		f = OpenOutFile(fileName);
		if (f == NULL)
		{
			printf("ERROR: Unable to write %s!\n", fileName);
			continue;
		}
		fwrite(&romData[ofs], 1, size, f);
		fclose(f);
		{
			char folder[1200];
			int n;
			/*samples/song1/, samples/song2/... (per Will, Dec 15 2026)*/
			snprintf(folder, sizeof(folder), "%s/samples", ctx->outPath);
			_mkdir(folder);
			if (mod->name != NULL)
				snprintf(folder, sizeof(folder), "%s/samples/%s", ctx->outPath, mod->name);
			else
				snprintf(folder, sizeof(folder), "%s/samples/song%u", ctx->outPath, (unsigned)(i + 1));
			n = MODWriteSamples(&romData[ofs], size, channels, numSamples, folder);
			printf("Module %u at 0x%08lX: \"%s\", %d channels, %d samples (%d written to WAV), %lu bytes\n",
				(unsigned)(i + 1), (unsigned long)mod->addr, title, channels, numSamples, n, size);
		}
		written++;
	}

	printf("%d module(s) written to %s\n", written, ctx->outPath);
	return written > 0 ? 1 : (program->numMods > 0 ? -1 : 0);
}
