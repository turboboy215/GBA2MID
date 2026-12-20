/*Bare PCM samples listed in the gamelist.

  A PCM program lists its samples in <samples>; each one is written as an 8-bit WAV file to the
  program's output folder, as <name>.wav or sample_XXXXXXXX.wav (the ROM address).

  Formats:
  s8, u8   addr, len (bytes) and rate (Hz) from the gamelist; loopStart/loopEnd optional.
  m4a      addr is an m4a-style WaveData header {u16 0, u8 0, u8 flags (0x40 = loop),
           u32 rate * 1024, u32 loop start, u32 size}, followed by signed 8-bit data.
           This is how games that start samples on m4a's channels directly store them.
           len, rate and the loop come from the header (a len or rate in the gamelist wins).
  adpcm    not converted yet (no codec is implemented).*/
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
