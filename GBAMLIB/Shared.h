/*GBAMLIB shared functions and the engine handler*/
#ifndef SHARED_H
#define SHARED_H

#include <stdio.h>
#include <stdint.h>
#include "Gamelist.h"

FILE* OpenOutFile(const char* path);

/*Everything an engine handler gets for one program*/
typedef struct
{
	const GLRom* rom;			/*database entry of the ROM*/
	const GLPart* part;			/*part the program belongs to*/
	const GLProgram* program;	/*the program to convert (table, entries, variant...)*/
	unsigned char* romData;		/*whole ROM file*/
	unsigned long romSize;
	const char* outPath;		/*folder to write this program's files to (already created)*/
} ConvContext;

/*An engine handler: returns 1 if converted, 0 if nothing was converted, -1 on an error*/
typedef int (*EngineProc)(const ConvContext* ctx);

/*Convert one program with its engine's handler (replaces the GB2MID "switch")*/
extern int ConvertProgram(const GLRom* rom, const GLPart* part, const GLProgram* program, unsigned char* romData, unsigned long romSize);

/*Function prototypes*/
extern unsigned short ReadLE16(unsigned char* Data);
extern unsigned short ReadBE16(unsigned char* Data);
extern unsigned long ReadLE32(unsigned char* Data);
extern unsigned long ReadBE32(unsigned char* Data);
extern int IsROMPtr(unsigned long ptr);
extern unsigned long ROMPtrToOfs(unsigned long ptr);
extern unsigned long OfsToPtr(unsigned long ofs);
extern int ReadROMPtr(unsigned char* Data, unsigned long romSize, unsigned long* ofs);
extern void Write8B(unsigned char* buffer, unsigned int value);
extern void WriteBE32(unsigned char* buffer, unsigned long value);
extern void WriteBE24(unsigned char* buffer, unsigned long value);
extern void WriteBE16(unsigned char* buffer, unsigned int value);
extern void WriteLE16(unsigned char* buffer, unsigned int value);
extern void WriteLE24(unsigned char* buffer, unsigned long value);
extern void WriteLE32(unsigned char* buffer, unsigned long value);
extern int midiBankSingle;
extern int sf2PerSong;
extern int gaxRaw;
extern unsigned int WriteNoteEvent(unsigned char* buffer, unsigned int pos, unsigned int note, int length, int delay, int firstNote, int curChan, int inst, int vol, int* progBank);
extern unsigned int WriteNoteEventOn(unsigned char* buffer, unsigned int pos, unsigned int note, int length, int delay, int firstNote, int curChan, int inst, int vol, int* progBank);
extern unsigned int WriteNoteEventOff(unsigned char* buffer, unsigned int pos, unsigned int note, int length, int delay, int firstNote, int curChan, int inst, int vol, int* progBank);
extern int WriteDeltaTime(unsigned char* buffer, unsigned int pos, unsigned int value);
extern int WriteWAV16(const char* fileName, const short* data, unsigned long numSamples, unsigned long rate, int loop, unsigned long loopStart, unsigned long loopEnd);
extern int WriteWAV8(const char* fileName, const unsigned char* data, unsigned long numSamples, unsigned long rate, int loop, unsigned long loopStart, unsigned long loopEnd);

unsigned int EventMap[256];

#endif
