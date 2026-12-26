/*Bare PCM samples listed in the gamelist.

  A PCM program lists its samples in <samples>; each one is written as an 8-bit WAV file to the
  program's output folder, as <name>.wav or sample_XXXXXXXX.wav (the ROM address).

  Formats:
  s8, u8   addr, len (bytes) and rate (Hz) from the gamelist; loopStart/loopEnd optional.
  m4a      addr is an m4a-style WaveData header {u16 0, u8 0, u8 flags (0x40 = loop),
           u32 rate * 1024, u32 loop start, u32 size}, followed by signed 8-bit data.
           This is how games that start samples on m4a's channels directly store them.
           len, rate and the loop come from the header (a len or rate in the gamelist wins).
  adpcm    codec="am3": the sound of the movie player that Kingdom Hearts: Chain of Memories (am3)
           and Lilo & Stitch (4X Technologies) use. addr is the movie's first sound block, len
           the bytes of all its blocks. A block is {u32 n, s16 sample, s16 step index (0-88),
           n / 32 words of 2-bit codes, low bits first}; it decodes to n / 2 samples. A code
           adds row[index][code] to the sample, then the index goes 1 up (odd codes) or down.
           Row i is {s, l, -s, -l} with s = IMA step i / 2 and l = IMA step i * 3 / 2, both
           cut to 16 bits as the player's table does. The player outputs the sample's high
           byte; the WAV gets the whole 16-bit sample.
  adpcm    codec="massmedia": the IMA ADPCM of Mass Media's sound library (The Lost Vikings, Rock N'
           Roll Racing, BlackThorne, Pac-Man Collection). len bytes of 4-bit codes, high nibble
           first, from sample 0 and step index 0; IMA's index and step tables, delta = step / 8
           (+ step, step / 2, step / 4 for code bits 2, 1, 0), the sample clamped to 16 bits.
           The mixer outputs the high byte. Written as an IMA ADPCM WAV (format 0x11, 256-byte
           blocks of 505 samples, with a fact chunk): the stream is cut into blocks without
           decoding it, so it plays back exactly as the game decodes it. Each block's header
           holds the sample and step index after one of the game's codes, which the WAV plays
           as the block's first sample; the block's other codes are repacked low nibble first.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <direct.h>
#include "PCM.h"

static void SafeFolder(char* out, size_t size, const char* name)
{
	size_t k = 0;
	if (name != NULL)
	{
		for (; *name && k + 1 < size; name++)
		{
			char c = *name;
			if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
				c = '_';
			out[k++] = c;
		}
	}
	while (k > 0 && (out[k - 1] == ' ' || out[k - 1] == '.'))
		k--;
	out[k] = '\0';
	if (k == 0)
		snprintf(out, size, "pcm");
}

static const short imaSteps[89] = {
	7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
	107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724,
	796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026,
	4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
	20350, 22385, 24623, 27086, 29794, 32767 };

/*The am3 movie sound (see the top). Returns the samples written to out (NULL: only counts them).*/
static unsigned long DecodeAm3(const unsigned char* data, unsigned long len, short* out)
{
	unsigned long pos = 0, count = 0;

	while (pos + 8 <= len)
	{
		unsigned long n = ReadLE32((unsigned char*)&data[pos]), words, w;
		long smp = (short)ReadLE16((unsigned char*)&data[pos + 4]);
		int idx = (short)ReadLE16((unsigned char*)&data[pos + 6]);

		if (n == 0 || (n & 0x1F) != 0 || idx < 0 || idx > 88)
			break;
		words = n / 32;
		pos += 8;
		if (pos + words * 4 > len)
			break;
		for (w = 0; w < words; w++, pos += 4)
		{
			unsigned long bits = ReadLE32((unsigned char*)&data[pos]);
			int j;
			for (j = 0; j < 16; j++, bits >>= 2)
			{
				int code = (int)(bits & 3);
				short s = (short)(imaSteps[idx] >> 1), l = (short)((imaSteps[idx] * 3) >> 1);
				smp += code == 0 ? s : code == 1 ? l : code == 2 ? -s : -l;
				if (out != NULL)
					out[count] = (short)(smp > 32767 ? 32767 : smp < -32768 ? -32768 : smp);
				count++;
				idx += (code & 1) ? 1 : -1;
				if (idx < 0)
					idx = 0;
				else if (idx > 88)
					idx = 88;
			}
		}
	}
	return count;
}

#define MM_BLOCK_ALIGN		256
#define MM_BLOCK_SAMPLES	((MM_BLOCK_ALIGN - 4) * 2 + 1)

/*Mass Media's IMA ADPCM (see the top) as an IMA ADPCM WAV file*/
static int WriteMassMediaWAV(const char* fileName, const unsigned char* data, unsigned long len, unsigned long rate)
{
	static const signed char indexAdj[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
	unsigned long numSamples = len * 2, numBlocks = (numSamples + MM_BLOCK_SAMPLES - 1) / MM_BLOCK_SAMPLES;
	unsigned long dataSize = numBlocks * MM_BLOCK_ALIGN, code = 0, b;
	unsigned char hdr[60], block[MM_BLOCK_ALIGN];
	long smp = 0;
	int idx = 0, ok;
	FILE* wav;

	if ((wav = OpenOutFile(fileName)) == NULL)
	{
		printf("ERROR: Unable to write to file %s!\n", fileName);
		return 0;
	}
	memcpy(hdr, "RIFF", 4);
	WriteLE32(&hdr[4], 4 + 28 + 12 + 8 + dataSize);
	memcpy(&hdr[8], "WAVEfmt ", 8);
	WriteLE32(&hdr[16], 20);
	WriteLE16(&hdr[20], 0x11);				/*IMA ADPCM*/
	WriteLE16(&hdr[22], 1);
	WriteLE32(&hdr[24], rate);
	WriteLE32(&hdr[28], (rate * MM_BLOCK_ALIGN + MM_BLOCK_SAMPLES / 2) / MM_BLOCK_SAMPLES);
	WriteLE16(&hdr[32], MM_BLOCK_ALIGN);
	WriteLE16(&hdr[34], 4);
	WriteLE16(&hdr[36], 2);
	WriteLE16(&hdr[38], MM_BLOCK_SAMPLES);
	memcpy(&hdr[40], "fact", 4);
	WriteLE32(&hdr[44], 4);
	WriteLE32(&hdr[48], numSamples);
	memcpy(&hdr[52], "data", 4);
	WriteLE32(&hdr[56], dataSize);
	ok = fwrite(hdr, 1, sizeof(hdr), wav) == sizeof(hdr);

	for (b = 0; b < numBlocks && ok; b++)
	{
		int k;
		memset(block, 0, sizeof(block));
		/*the block's first sample: the game's next code, decoded here*/
		if (code < numSamples)
		{
			int c = (code & 1) ? data[code / 2] & 15 : data[code / 2] >> 4, step = imaSteps[idx];
			long delta = step >> 3;
			if (c & 4)
				delta += step;
			if (c & 2)
				delta += step >> 1;
			if (c & 1)
				delta += step >> 2;
			smp += (c & 8) ? -delta : delta;
			if (smp > 32767)
				smp = 32767;
			else if (smp < -32768)
				smp = -32768;
			idx += indexAdj[c & 7];
			if (idx < 0)
				idx = 0;
			else if (idx > 88)
				idx = 88;
			code++;
		}
		WriteLE16(&block[0], (unsigned int)(smp & 0xFFFF));
		block[2] = (unsigned char)idx;
		/*the next 504 codes as they are, low nibble first; the state follows them for the next header*/
		for (k = 0; k < (MM_BLOCK_ALIGN - 4) * 2 && code < numSamples; k++, code++)
		{
			int c = (code & 1) ? data[code / 2] & 15 : data[code / 2] >> 4, step = imaSteps[idx];
			long delta = step >> 3;
			block[4 + k / 2] |= (unsigned char)((k & 1) ? c << 4 : c);
			if (c & 4)
				delta += step;
			if (c & 2)
				delta += step >> 1;
			if (c & 1)
				delta += step >> 2;
			smp += (c & 8) ? -delta : delta;
			if (smp > 32767)
				smp = 32767;
			else if (smp < -32768)
				smp = -32768;
			idx += indexAdj[c & 7];
			if (idx < 0)
				idx = 0;
			else if (idx > 88)
				idx = 88;
		}
		ok = fwrite(block, 1, MM_BLOCK_ALIGN, wav) == MM_BLOCK_ALIGN;
	}
	fclose(wav);
	return ok;
}

int PCMProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	char fileName[1400];
	const char* path = ctx->outPath;
	unsigned char* tmp;
	size_t i;
	int written = 0, err = 0;


	for (i = 0; i < program->numSamples; i++)
	{
		const GLSample* s = &program->samples[i];
		unsigned long ofs, len = s->len, rate = s->rate, ls = s->loopStart, le = s->loopEnd, n;
		int loop = s->hasLoop;

		if (!IsROMPtr(s->addr) || (ofs = ROMPtrToOfs(s->addr)) >= ctx->romSize)
		{
			printf("Sample 0x%08lX: not in the ROM, skipped\n", (unsigned long)s->addr);
			err = 1;
			continue;
		}
		if (s->format == PCM_M4A)
		{
			unsigned long freq, start, size;
			if (ofs + 16 > ctx->romSize || ctx->romData[ofs] != 0 || ctx->romData[ofs + 1] != 0 || ctx->romData[ofs + 2] != 0)
			{
				printf("Sample 0x%08lX: not an uncompressed m4a sample header, skipped\n", (unsigned long)s->addr);
				err = 1;
				continue;
			}
			freq = ReadLE32(&ctx->romData[ofs + 4]);
			start = ReadLE32(&ctx->romData[ofs + 8]);
			size = ReadLE32(&ctx->romData[ofs + 12]);
			if (len == 0)
				len = size;
			if (rate == 0)
				rate = (freq + 512) / 1024;
			if (!s->hasLoop && (ctx->romData[ofs + 3] & 0x40) && start < size)
			{
				loop = 1;
				ls = start;
				le = size;
			}
			ofs += 16;
		}
		else if (s->format == PCM_ADPCM && s->codec != NULL && strcmp(s->codec, "am3") == 0)
		{
			unsigned long count;
			short* pcm;
			if (len == 0 || rate == 0 || ofs + len > ctx->romSize || (count = DecodeAm3(&ctx->romData[ofs], len, NULL)) == 0)
			{
				printf("Sample 0x%08lX: no am3 sound blocks, skipped\n", (unsigned long)s->addr);
				err = 1;
				continue;
			}
			pcm = (short*)malloc(count * sizeof(short));
			if (pcm == NULL)
				return -1;
			DecodeAm3(&ctx->romData[ofs], len, pcm);
			if (s->name != NULL)
			{
				char safe[256];
				SafeFolder(safe, sizeof(safe), s->name);
				snprintf(fileName, sizeof(fileName), "%s/%s.wav", path, safe);
			}
			else
				snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", path, (unsigned long)s->addr);
			if (WriteWAV16(fileName, pcm, count, rate, 0, 0, 0))
				written++;
			else
				err = 1;
			free(pcm);
			continue;
		}
		else if (s->format == PCM_ADPCM && s->codec != NULL && strcmp(s->codec, "massmedia") == 0)
		{
			if (len == 0 || rate == 0 || ofs + len > ctx->romSize)
			{
				printf("Sample 0x%08lX: bad length or rate, skipped\n", (unsigned long)s->addr);
				err = 1;
				continue;
			}
			if (s->name != NULL)
			{
				char safe[256];
				SafeFolder(safe, sizeof(safe), s->name);
				snprintf(fileName, sizeof(fileName), "%s/%s.wav", path, safe);
			}
			else
				snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", path, (unsigned long)s->addr);
			if (WriteMassMediaWAV(fileName, &ctx->romData[ofs], len, rate))
				written++;
			else
				err = 1;
			continue;
		}
		else if (s->format != PCM_S8 && s->format != PCM_U8)
		{
			printf("Sample 0x%08lX: format not supported yet, skipped\n", (unsigned long)s->addr);
			continue;
		}
		if (len == 0 || rate == 0 || ofs + len > ctx->romSize)
		{
			printf("Sample 0x%08lX: bad length or rate, skipped\n", (unsigned long)s->addr);
			err = 1;
			continue;
		}

		tmp = (unsigned char*)malloc(len);
		if (tmp == NULL)
			return -1;
		for (n = 0; n < len; n++)
			tmp[n] = s->format == PCM_U8 ? ctx->romData[ofs + n] : (unsigned char)(ctx->romData[ofs + n] ^ 0x80);

		if (s->name != NULL)
		{
			char safe[256];
			SafeFolder(safe, sizeof(safe), s->name);
			snprintf(fileName, sizeof(fileName), "%s/%s.wav", path, safe);
		}
		else
			snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", path, (unsigned long)s->addr);
		if (loop && le > len)
			le = len;
		if (WriteWAV8(fileName, tmp, len, rate, loop && le > ls, ls, le > 0 ? le - 1 : 0))
			written++;
		else
			err = 1;
		free(tmp);
	}
	printf("PCM: %d sample(s) written\n", written);
	return err ? -1 : (written > 0);
}
