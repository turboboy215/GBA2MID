/*The ending song of Kingdom Hearts: Chain of Memories.

  During the staff roll the game stops MP2K and streams one song from the cartridge: mono samples
  at 21024 Hz on FIFO A. The stream is a chain of frames. A frame's first word has the mark 0x53 in
  its low byte; its bytes 2 and 3 (big-endian) give the words to the next frame; its data follow
  the word. A word without the mark ends the stream. Each frame decodes to 512 samples, which the
  game writes into a ring of 2048 32-bit samples and plays as their bits 8-15.

  The frame decoder is a transform codec of about 3 KB of Thumb and ARM code (bit fields, three
  block modes, an 8-point transform with tables). It is run here, on GBAMLIB's ARM interpreter,
  exactly as the game runs it: decoder(frame data, ring, position in the ring). The gamelist gives
  the stream, the decoder and the rate (see agblib's and gsf's notes on the same player).

  Output: "Ending.wav", 16-bit (the 32-bit samples, clipped), at the rate given.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include "KHStream.h"
#include "ARMCPU.h"

#define RING_ADDR	0x03000000u		/*where the ring is placed for the decoder*/
#define RING_SIZE	2048

int KHStreamProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	unsigned long ofs, pos, frames = 0, n = 0, cap;
	ArmCpu* cpu;
	short* pcm;
	char fileName[1400];
	uint32_t ringPos = 0;
	int ok;

	if (!IsROMPtr(program->table) || (ofs = ROMPtrToOfs(program->table)) >= ctx->romSize ||
		!IsROMPtr(program->decoder & ~1u) || program->rate == 0)
	{
		printf("KHSTREAM: bad stream, decoder or rate\n");
		return -1;
	}

	/*count the frames*/
	for (pos = ofs; pos + 4 <= ctx->romSize; frames++)
	{
		unsigned long w = ReadLE32(&ctx->romData[pos]), step = ((w >> 8) & 0xFF00) | (w >> 24);
		if ((w & 0xFF) != KHS_FRAME_MARK || step == 0)
			break;
		pos += step * 4;
	}
	if (frames == 0)
	{
		printf("KHSTREAM: no frame at 0x%08lX\n", (unsigned long)program->table);
		return -1;
	}

	cpu = (ArmCpu*)malloc(sizeof(ArmCpu));
	cap = frames * KHS_FRAME_SAMPLES;
	pcm = (short*)malloc(cap * sizeof(short));
	if (cpu == NULL || pcm == NULL)
	{
		free(cpu);
		free(pcm);
		return -1;
	}
	ArmInit(cpu, ctx->romData, ctx->romSize);

	ok = 1;
	for (pos = ofs; n < cap; )
	{
		unsigned long w = ReadLE32(&ctx->romData[pos]), step = ((w >> 8) & 0xFF00) | (w >> 24), k;
		uint32_t args[3];

		args[0] = OfsToPtr(pos + 4);
		args[1] = RING_ADDR;
		args[2] = ringPos;
		if (ArmCall(cpu, program->decoder, args, 3, 20000000ULL) < 0)
		{
			printf("KHSTREAM: the decoder failed at frame %lu (pc 0x%08lX)\n", n / KHS_FRAME_SAMPLES, (unsigned long)cpu->badPc);
			ok = 0;
			break;
		}
		for (k = 0; k < KHS_FRAME_SAMPLES; k++)
		{
			int32_t v = (int32_t)ArmRead32(cpu, RING_ADDR + 4 * ((ringPos + k) & (RING_SIZE - 1)));
			pcm[n++] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
		}
		ringPos = (ringPos + KHS_FRAME_SAMPLES) & (RING_SIZE - 1);
		pos += step * 4;
	}

	snprintf(fileName, sizeof(fileName), "%s/Ending.wav", ctx->outPath);
	if (n > 0 && !WriteWAV16(fileName, pcm, n, program->rate, 0, 0, 0))
		ok = 0;
	printf("KHSTREAM: %lu frames, %.1f seconds%s\n", n / KHS_FRAME_SAMPLES, (double)n / program->rate, ok ? "" : " (incomplete)");
	free(cpu);
	free(pcm);
	return ok ? 1 : (n > 0 ? -1 : 0);
}
