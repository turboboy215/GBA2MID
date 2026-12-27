#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <math.h>
#include <direct.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "Shared.h"
#include "WAV.h"

/*Address space of the part being converted (see ConvertProgram):
  a cart part uses the cart ROM at 0x08000000, a multiboot part uses its image in work RAM*/
static int addrMultiboot;			/*1 while a multiboot part is being converted*/
static unsigned long addrLoad;		/*load address of the multiboot image*/
static unsigned long addrSize;		/*size of the multiboot image*/

/*Engine modules*/
#include "MP2K.h"
#include "MOD.h"
#include "KCEO.h"
#include "SMF.h"
#include "NintSMA.h"
#include "Polarium.h"
#include "AlphaDrm.h"
#include "MusyX.h"
#include "RARE.h"
#include "GAX.h"
#include "KHStream.h"
#include "Krawall.h"
#include "GBAMOD.h"
#include "Engine.h"
#include "RADriver.h"
#include "Sakura.h"
#include "MVSDK.h"
#include "PCM.h"

/*Open an output file for writing. A path over Windows' 260-character limit (long game names
  used twice, as folder and SoundFont name) is retried as an extended-length \\?\ path*/
FILE* OpenOutFile(const char* path)
{
	FILE* f = fopen(path, "wb");
#ifdef _WIN32
	if (f == NULL)
	{
		char full[1024];
		char longPath[1100];
		size_t i;
		/*GetFullPathNameA stops at 260 characters too, so join the working folder by hand*/
		if (path[0] != 0 && path[1] == ':')
			snprintf(full, sizeof(full), "%s", path);
		else if (_getcwd(full, sizeof(full) - 1) != NULL)
		{
			size_t len = strlen(full);
			snprintf(full + len, sizeof(full) - len, "\\%s", path);
		}
		else
			full[0] = 0;
		if (full[0] != 0)
		{
			for (i = 0; full[i]; i++)
				if (full[i] == '/')
					full[i] = '\\';
			snprintf(longPath, sizeof(longPath), "\\\\?\\%s", full);
			f = fopen(longPath, "wb");
		}
	}
#endif
	return f;
}

/*Engine handler table: one entry per EngineID (GBA2MID.h).
  An engine without a handler yet is left out and is NULL.
  To add an engine: write its xxxProc, include its header above and add one line here.*/
static const EngineProc engineProcs[ENGINE_COUNT] =
{
	[ENGINE_MP2K] = MP2KProc,
	[ENGINE_MOD] = MODProc,
	[ENGINE_KCEO] = KCEOProc,
	[ENGINE_SMF] = SMFProc,
	[ENGINE_SMA] = NintSMAProc,
	[ENGINE_POLARIUM] = PolariumProc,
	[ENGINE_ALPHADREAM] = AlphaDrmProc,
	[ENGINE_MUSYX] = MusyXProc,
	[ENGINE_RARE] = RareProc,
	[ENGINE_GAX] = GAXProc,
	[ENGINE_KHSTREAM] = KHStreamProc,
	[ENGINE_KRAWALL] = KrawallProc,
	[ENGINE_GBAMODPLAY] = GBAModPlayProc,
	[ENGINE_ENGINESOFT] = EngineSoftProc,
	[ENGINE_RADRIVER] = RADriverProc,
	[ENGINE_SAKURA] = SakuraProc,
	[ENGINE_MVDK] = MVSDKProc,
	[ENGINE_PCM] = PCMProc,
};

static int ConvertMultiboot(ConvContext* ctx, EngineProc proc);

/*Add one folder level to an output path and create the folder*/
static void AddFolder(char* path, size_t pathSize, const char* name)
{
	size_t len;

	len = strlen(path);
	if (len > 0)
	{
		snprintf(path + len, pathSize - len, "/%s", name);
	}
	else
	{
		snprintf(path, pathSize, "%s", name);
	}
	_mkdir(path);
}

/*Convert one program with its engine's handler*/
int ConvertProgram(const GLRom* rom, const GLPart* part, const GLProgram* program, unsigned char* romData, unsigned long romSize)
{
	ConvContext ctx;
	EngineProc proc;
	char outPath[1024];
	char partName[32];

	if (program->skip != SKIP_NONE)
	{
		return 0;
	}

	if (program->engine < 0 || program->engine >= ENGINE_COUNT)
	{
		printf("ERROR: Part %lu program %lu has an invalid engine!\n", (unsigned long)part->id, (unsigned long)program->id);
		return -1;
	}

	proc = engineProcs[program->engine];
	if (proc == NULL)
	{
		printf("Part %lu program %lu: %s handler not written yet.\n", (unsigned long)part->id,
			(unsigned long)program->id, program->engineName);
		return 0;
	}

	int multiProg;

	/*Output folders: ROM name, then the part (if more than one), then the program (if more than one)*/
	outPath[0] = 0;
	AddFolder(outPath, sizeof(outPath), rom->name);
	if (rom->numParts > 1)
	{
		if (part->name != NULL)
		{
			AddFolder(outPath, sizeof(outPath), part->name);
		}
		else
		{
			snprintf(partName, sizeof(partName), "Part %lu", (unsigned long)part->id);
			AddFolder(outPath, sizeof(outPath), partName);
		}
	}
	/*A program folder only when the part has more than one program to convert: an incomplete
	  program next to it (missing sound effects, an unanalysed menu) is never output*/
	{
		size_t k;
		int convertible = 0;
		for (k = 0; k < part->numPrograms; k++)
			if (!part->programs[k].incomplete)
				convertible++;
		multiProg = convertible > 1;
	}
	if (multiProg)
	{
		if (program->name != NULL)
		{
			AddFolder(outPath, sizeof(outPath), program->name);
		}
		else
		{
			/*Programs of the same engine in one part get their id added (MP2K 1, MP2K 2)*/
			size_t k;
			int same = 0;
			for (k = 0; k < part->numPrograms; k++)
				if (part->programs[k].name == NULL && strcmp(part->programs[k].engineName, program->engineName) == 0)
					same++;
			if (same > 1)
			{
				char progName[64];
				snprintf(progName, sizeof(progName), "%s %lu", program->engineName, (unsigned long)program->id);
				AddFolder(outPath, sizeof(outPath), progName);
			}
			else
			{
				AddFolder(outPath, sizeof(outPath), program->engineName);
			}
		}
	}

	ctx.rom = rom;
	ctx.part = part;
	ctx.program = program;
	ctx.romData = romData;
	ctx.romSize = romSize;
	ctx.outPath = outPath;

	if (part->numUnpacks > 0)
	{
		printf("WARNING: Part %lu has unpack steps, which are not supported yet; they are ignored.\n", (unsigned long)part->id);
	}

	if (part->type != PART_MULTIBOOT)
	{
		return proc(&ctx);
	}

	/*Multiboot part: the game copies the client program from the cart into work RAM
	  and its pointers point there, so build that copy and convert from it*/
	return ConvertMultiboot(&ctx, proc);
}

/*Convert a program of a multiboot part from a copy of its multiboot image*/
static int ConvertMultiboot(ConvContext* ctx, EngineProc proc)
{
	const GLPart* part = ctx->part;
	unsigned char* image;
	unsigned long copySize;
	int result;

	if (part->fileOfs >= ctx->romSize)
	{
		printf("ERROR: Part %lu: multiboot image at 0x%lX is past the end of the ROM!\n", (unsigned long)part->id, (unsigned long)part->fileOfs);
		return -1;
	}

	/*The image is "size" bytes; anything past the end of the ROM file stays 0*/
	image = (unsigned char*)calloc(part->size, 1);
	if (image == NULL)
	{
		printf("ERROR: Out of memory!\n");
		return -1;
	}
	copySize = part->size;
	if (copySize > ctx->romSize - part->fileOfs)
	{
		copySize = ctx->romSize - part->fileOfs;
	}
	memcpy(image, &ctx->romData[part->fileOfs], copySize);

	addrMultiboot = 1;
	addrLoad = part->load;
	addrSize = part->size;
	ctx->romData = image;
	ctx->romSize = part->size;

	result = proc(ctx);

	addrMultiboot = 0;
	free(image);
	return result;
}

/*Convert little-endian pointer to big-endian*/
unsigned short ReadLE16(unsigned char* Data)
{
	return (Data[0] << 0) | (Data[1] << 8);
}

/*Store big-endian pointer*/
unsigned short ReadBE16(unsigned char* Data)
{
	return (Data[0] << 8) | (Data[1] << 0);
}

/*Read a 32-bit little-endian value (GBA pointers and most GBA data)*/
unsigned long ReadLE32(unsigned char* Data)
{
	return ((unsigned long)Data[0] << 0) | ((unsigned long)Data[1] << 8) | ((unsigned long)Data[2] << 16) | ((unsigned long)Data[3] << 24);
}

/*Read a 32-bit big-endian value*/
unsigned long ReadBE32(unsigned char* Data)
{
	return ((unsigned long)Data[0] << 24) | ((unsigned long)Data[1] << 16) | ((unsigned long)Data[2] << 8) | ((unsigned long)Data[3] << 0);
}

/*Check whether a value points into the data being converted:
  cart ROM 0x08000000-0x0DFFFFFF (the ROM and its two wait-state mirrors 0x0A/0x0C),
  or for a multiboot part, its image in work RAM*/
int IsROMPtr(unsigned long ptr)
{
	if (addrMultiboot)
	{
		return ptr >= addrLoad && ptr - addrLoad < addrSize;
	}

	if (ptr >= 0x08000000 && ptr < 0x0E000000)
	{
		return 1;
	}
	else
	{
		return 0;
	}
}

/*Convert a pointer to an offset in the data being converted
  (cart: ROM file offset, any mirror; multiboot: offset in the image)*/
unsigned long ROMPtrToOfs(unsigned long ptr)
{
	if (addrMultiboot)
	{
		if (IsROMPtr(ptr) == 0)
		{
			return 0xFFFFFFFF;	/*outside the image: fails every size check*/
		}
		return ptr - addrLoad;
	}

	return ptr & 0x01FFFFFF;
}

/*Convert an offset in the data being converted back to a GBA address (for messages and file names)*/
unsigned long OfsToPtr(unsigned long ofs)
{
	if (addrMultiboot)
	{
		return ofs + addrLoad;
	}
	return ofs + 0x08000000;
}

/*Read a 32-bit pointer and convert it to a ROM file offset*/
/*Returns 1 if it is a ROM pointer inside the file, otherwise 0 (ofs is then not changed)*/
int ReadROMPtr(unsigned char* Data, unsigned long romSize, unsigned long* ofs)
{
	unsigned long ptr;

	ptr = ReadLE32(Data);

	if (IsROMPtr(ptr) == 0)
	{
		return 0;
	}

	if (ROMPtrToOfs(ptr) >= romSize)
	{
		return 0;
	}

	*ofs = ROMPtrToOfs(ptr);
	return 1;
}

void Write8B(unsigned char* buffer, unsigned int value)
{
	buffer[0x00] = value;
}

void WriteBE32(unsigned char* buffer, unsigned long value)
{
	buffer[0x00] = (value & 0xFF000000) >> 24;
	buffer[0x01] = (value & 0x00FF0000) >> 16;
	buffer[0x02] = (value & 0x0000FF00) >> 8;
	buffer[0x03] = (value & 0x000000FF) >> 0;

	return;
}

void WriteBE24(unsigned char* buffer, unsigned long value)
{
	buffer[0x00] = (value & 0xFF0000) >> 16;
	buffer[0x01] = (value & 0x00FF00) >> 8;
	buffer[0x02] = (value & 0x0000FF) >> 0;

	return;
}

void WriteBE16(unsigned char* buffer, unsigned int value)
{
	buffer[0x00] = (value & 0xFF00) >> 8;
	buffer[0x01] = (value & 0x00FF) >> 0;

	return;
}

void WriteLE16(unsigned char* buffer, unsigned int value)
{
	buffer[0x00] = (value & 0x00FF) >> 0;
	buffer[0x01] = (value & 0xFF00) >> 8;

	return;
}

void WriteLE24(unsigned char* buffer, unsigned long value)
{
	buffer[0x00] = (value & 0x0000FF) >> 0;
	buffer[0x01] = (value & 0x00FF00) >> 8;
	buffer[0x02] = (value & 0xFF0000) >> 16;

	return;
}

void WriteLE32(unsigned char* buffer, unsigned long value)
{
	buffer[0x00] = (value & 0x000000FF) >> 0;
	buffer[0x01] = (value & 0x0000FF00) >> 8;
	buffer[0x02] = (value & 0x00FF0000) >> 16;
	buffer[0x03] = (value & 0xFF000000) >> 24;

	return;
}

/*Bank select style. 0 (default): CC0 = bank % 128, CC32 = bank / 128, and every 128 banks go in
  their own SoundFont. 1 (-onesf2): one SoundFont, bank = CC0 * 128 + CC32 (MMA/XG style, as in
  GBAMusRiper's -xg option); players must read CC32 (e.g. FluidSynth with bank-select mode mma)*/
int midiBankSingle = 0;

/*MusyX: 0 (default): one SoundFont per sound project, program change = object number.
  1 (-songsf2): one SoundFont per song, program change = the song's own program number*/
int sf2PerSong = 0;
/*GAX: 0 = render instruments with sequences per note (default); 1 (-gaxraw): plain XM instruments,
  the sequences written to instruments.txt*/
int gaxRaw = 0;

unsigned int WriteNoteEvent(unsigned char* buffer, unsigned int pos, unsigned int note, int length, int delay, int firstNote, int curChan, int inst, int vol, int* progBank)
{
	int deltaValue;
	int midiBank;
	int midiProg;
	int bankChanged;
	unsigned char bankStatus;
	midiBank = inst / 128;
	midiProg = inst % 128;
	bankChanged = (midiBank != *progBank);
	deltaValue = WriteDeltaTime(buffer, pos, delay);
	pos += deltaValue;

	if (firstNote == 1 || bankChanged == 1)
	{
		if (bankChanged == 1)
		{
			bankStatus = 0xB0 | curChan;

			/*Bank Select MSB (CC0): banks past 127 continue in the LSB (MP2K games with more
			  than 128 voicegroups, whose banks go in further SoundFonts)*/
			Write8B(&buffer[pos], bankStatus);
			Write8B(&buffer[pos + 1], 0x00);
			Write8B(&buffer[pos + 2], midiBankSingle ? (midiBank >> 7) & 0x7F : midiBank & 0x7F);
			pos += 3;
			/*Delta 0*/
			Write8B(&buffer[pos], 0);
			pos++;

			/*Bank Select LSB (CC32)*/
			Write8B(&buffer[pos], bankStatus);
			Write8B(&buffer[pos + 1], 0x20);
			Write8B(&buffer[pos + 2], midiBankSingle ? midiBank & 0x7F : (midiBank >> 7) & 0x7F);
			pos += 3;
			/*Delta 0*/
			Write8B(&buffer[pos], 0);
			pos++;

			*progBank = midiBank;
		}
		Write8B(&buffer[pos], 0xC0 | curChan);


		Write8B(&buffer[pos + 1], midiProg);
		Write8B(&buffer[pos + 2], 0);

		Write8B(&buffer[pos + 3], 0x90 | curChan);

		pos += 4;
	}

	Write8B(&buffer[pos], note);
	pos++;
	Write8B(&buffer[pos], vol);
	pos++;

	deltaValue = WriteDeltaTime(buffer, pos, length);
	pos += deltaValue;

	Write8B(&buffer[pos], note);
	pos++;
	Write8B(&buffer[pos], 0);
	pos++;

	return pos;

}

unsigned int WriteNoteEventOn(unsigned char* buffer, unsigned int pos, unsigned int note, int length, int delay, int firstNote, int curChan, int inst, int vol, int* progBank)
{
	int deltaValue;
	int midiBank;
	int midiProg;
	int bankChanged;
	unsigned char bankStatus;
	midiBank = inst / 128;
	midiProg = inst % 128;
	bankChanged = (midiBank != *progBank);
	deltaValue = WriteDeltaTime(buffer, pos, delay);
	pos += deltaValue;

	if (firstNote == 1 || bankChanged == 1)
	{
		if (bankChanged == 1)
		{
			bankStatus = 0xB0 | curChan;

			/*Bank Select MSB (CC0): banks past 127 continue in the LSB (MP2K games with more
			  than 128 voicegroups, whose banks go in further SoundFonts)*/
			Write8B(&buffer[pos], bankStatus);
			Write8B(&buffer[pos + 1], 0x00);
			Write8B(&buffer[pos + 2], midiBankSingle ? (midiBank >> 7) & 0x7F : midiBank & 0x7F);
			pos += 3;
			/*Delta 0*/
			Write8B(&buffer[pos], 0);
			pos++;

			/*Bank Select LSB (CC32)*/
			Write8B(&buffer[pos], bankStatus);
			Write8B(&buffer[pos + 1], 0x20);
			Write8B(&buffer[pos + 2], midiBankSingle ? midiBank & 0x7F : (midiBank >> 7) & 0x7F);
			pos += 3;
			/*Delta 0*/
			Write8B(&buffer[pos], 0);
			pos++;

			*progBank = midiBank;
		}
		Write8B(&buffer[pos], 0xC0 | curChan);

		Write8B(&buffer[pos + 1], midiProg);
		Write8B(&buffer[pos + 2], 0);

		Write8B(&buffer[pos + 3], 0x90 | curChan);

		pos += 4;
	}

	Write8B(&buffer[pos], note);
	pos++;
	Write8B(&buffer[pos], vol);
	pos++;

	return pos;

}

unsigned int WriteNoteEventOff(unsigned char* buffer, unsigned int pos, unsigned int note, int length, int delay, int firstNote, int curChan, int inst, int vol, int* progBank)
{
	int deltaValue;

	deltaValue = WriteDeltaTime(buffer, pos, delay);
	pos += deltaValue;

	if (firstNote == 1)
	{
		Write8B(&buffer[pos], 0x90 | curChan);

		pos++;
	}

	Write8B(&buffer[pos], note);
	pos++;
	Write8B(&buffer[pos], 0);
	pos++;

	return pos;
}

int WriteDeltaTime(unsigned char* buffer, unsigned int pos, unsigned int value)
{
	unsigned char valSize;
	unsigned char* valData;
	unsigned int tempLen;
	unsigned int curPos;

	valSize = 0;
	tempLen = value;

	if (value == 0)
	{
		buffer[pos] = 0;
		return 1;
	}

	while (tempLen != 0)
	{
		tempLen >>= 7;
		valSize++;
	}

	valData = &buffer[pos];
	curPos = valSize;
	tempLen = value;

	while (tempLen != 0)
	{
		curPos--;
		valData[curPos] = 128 | (tempLen & 127);
		tempLen >>= 7;
	}

	valData[valSize - 1] &= 127;

	pos += valSize;

	if (value == 0)
	{
		valSize = 1;
	}
	return valSize;
}

/*Write an 8-bit mono WAV file. "data" must already be unsigned (0x80 = silence).
  If "loop" is not 0, a "smpl" chunk is added with one forward loop from
  loopStart to loopEnd (both in samples; loopEnd is the last sample played).
  Returns 1 on success, 0 on an error*/
int WriteWAV8(const char* fileName, const unsigned char* data, unsigned long numSamples, unsigned long rate, int loop, unsigned long loopStart, unsigned long loopEnd)
{
	FILE* wav;
	struct header wavHeader;
	unsigned char smpl[68];
	unsigned long riffSize;
	unsigned char pad = 0;

	if ((wav = OpenOutFile(fileName)) == NULL)
	{
		printf("ERROR: Unable to write to file %s!\n", fileName);
		return 0;
	}

	/*RIFF size: "WAVE" + fmt chunk + data chunk (padded to an even size) + smpl chunk*/
	riffSize = 4 + 24 + 8 + numSamples + (numSamples & 1);
	if (loop)
	{
		riffSize += 68;
	}

	/*Main header (WAV.h): RIFF, fmt and the start of the data chunk*/
	memcpy(wavHeader.riffID, "RIFF", 4);
	wavHeader.fileSize = riffSize;
	memcpy(wavHeader.waveID, "WAVE", 4);
	memcpy(wavHeader.fmtID, "fmt ", 4);
	wavHeader.blockAlign = 16;				/*size of the fmt chunk*/
	wavHeader.dataFmt = 1;					/*PCM*/
	wavHeader.channels = 1;
	wavHeader.sampleRate = rate;
	wavHeader.byteRate = rate;				/*1 byte per sample*/
	wavHeader.bytesPerSamp = 1;
	wavHeader.bits = 8;
	memcpy(wavHeader.dataID, "data", 4);
	wavHeader.dataSize = numSamples;

	fwrite(&wavHeader, sizeof(wavHeader), 1, wav);
	fwrite(data, 1, numSamples, wav);
	if (numSamples & 1)
	{
		/*RIFF chunks must have an even size*/
		fwrite(&pad, 1, 1, wav);
	}

	/*"smpl" chunk with one loop*/
	if (loop)
	{
		memset(smpl, 0, sizeof(smpl));
		WriteBE32(&smpl[0], 0x736D706C);	/*"smpl"*/
		WriteLE32(&smpl[4], 60);
		WriteLE32(&smpl[8], 0);				/*manufacturer*/
		WriteLE32(&smpl[12], 0);			/*product*/
		WriteLE32(&smpl[16], 1000000000 / rate);	/*sample period in nanoseconds*/
		WriteLE32(&smpl[20], 60);			/*MIDI unity note: middle C*/
		WriteLE32(&smpl[24], 0);			/*pitch fraction*/
		WriteLE32(&smpl[28], 0);			/*SMPTE format*/
		WriteLE32(&smpl[32], 0);			/*SMPTE offset*/
		WriteLE32(&smpl[36], 1);			/*number of loops*/
		WriteLE32(&smpl[40], 0);			/*sampler data size*/
		WriteLE32(&smpl[44], 0);			/*loop ID*/
		WriteLE32(&smpl[48], 0);			/*loop type: forward*/
		WriteLE32(&smpl[52], loopStart);
		WriteLE32(&smpl[56], loopEnd);
		WriteLE32(&smpl[60], 0);			/*fraction*/
		WriteLE32(&smpl[64], 0);			/*play count: forever*/
		fwrite(smpl, 1, 68, wav);
	}

	fclose(wav);
	return 1;
}

/*Write a 16-bit mono WAV file (same as WriteWAV8, signed 16-bit little-endian data).
  If "loop" is not 0, a "smpl" chunk is added with one forward loop from
  loopStart to loopEnd (both in samples; loopEnd is the last sample played).
  Returns 1 on success, 0 on an error*/
int WriteWAV16(const char* fileName, const short* data, unsigned long numSamples, unsigned long rate, int loop, unsigned long loopStart, unsigned long loopEnd)
{
	FILE* wav;
	struct header wavHeader;
	unsigned char smpl[68];
	unsigned long riffSize;
	unsigned char pad = 0;

	if ((wav = OpenOutFile(fileName)) == NULL)
	{
		printf("ERROR: Unable to write to file %s!\n", fileName);
		return 0;
	}

	/*RIFF size: "WAVE" + fmt chunk + data chunk (padded to an even size) + smpl chunk*/
	riffSize = 4 + 24 + 8 + numSamples * 2;
	if (loop)
	{
		riffSize += 68;
	}

	/*Main header (WAV.h): RIFF, fmt and the start of the data chunk*/
	memcpy(wavHeader.riffID, "RIFF", 4);
	wavHeader.fileSize = riffSize;
	memcpy(wavHeader.waveID, "WAVE", 4);
	memcpy(wavHeader.fmtID, "fmt ", 4);
	wavHeader.blockAlign = 16;				/*size of the fmt chunk*/
	wavHeader.dataFmt = 1;					/*PCM*/
	wavHeader.channels = 1;
	wavHeader.sampleRate = rate;
	wavHeader.byteRate = rate * 2;			/*2 bytes per sample*/
	wavHeader.bytesPerSamp = 2;
	wavHeader.bits = 16;
	memcpy(wavHeader.dataID, "data", 4);
	wavHeader.dataSize = numSamples * 2;

	fwrite(&wavHeader, sizeof(wavHeader), 1, wav);
	{
		unsigned long k;
		for (k = 0; k < numSamples; k++)
		{
			unsigned char b[2];
			b[0] = (unsigned char)(data[k] & 0xFF);
			b[1] = (unsigned char)((data[k] >> 8) & 0xFF);
			fwrite(b, 1, 2, wav);
		}
	}

	/*"smpl" chunk with one loop*/
	if (loop)
	{
		memset(smpl, 0, sizeof(smpl));
		WriteBE32(&smpl[0], 0x736D706C);	/*"smpl"*/
		WriteLE32(&smpl[4], 60);
		WriteLE32(&smpl[8], 0);				/*manufacturer*/
		WriteLE32(&smpl[12], 0);			/*product*/
		WriteLE32(&smpl[16], 1000000000 / rate);	/*sample period in nanoseconds*/
		WriteLE32(&smpl[20], 60);			/*MIDI unity note: middle C*/
		WriteLE32(&smpl[24], 0);			/*pitch fraction*/
		WriteLE32(&smpl[28], 0);			/*SMPTE format*/
		WriteLE32(&smpl[32], 0);			/*SMPTE offset*/
		WriteLE32(&smpl[36], 1);			/*number of loops*/
		WriteLE32(&smpl[40], 0);			/*sampler data size*/
		WriteLE32(&smpl[44], 0);			/*loop ID*/
		WriteLE32(&smpl[48], 0);			/*loop type: forward*/
		WriteLE32(&smpl[52], loopStart);
		WriteLE32(&smpl[56], loopEnd);
		WriteLE32(&smpl[60], 0);			/*fraction*/
		WriteLE32(&smpl[64], 0);			/*play count: forever*/
		fwrite(smpl, 1, 68, wav);
	}

	fclose(wav);
	return 1;
}
