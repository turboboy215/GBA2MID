/*AGB MediaPlayer 2000 (M4A) (Nintendo/Smash)*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "MP2K.h"
#include "MP2KSF2.h"

/*Lengths for waits (0x80-0xB0 = entries 0-48) and notes (0xD0-0xFF = entries 1-48)*/
static const unsigned char MP2KLengths[49] =
{
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
	16, 17, 18, 19, 20, 21, 22, 23, 24, 28, 30, 32, 36, 40, 42, 44,
	48, 52, 54, 56, 60, 64, 66, 68, 72, 76, 78, 80, 84, 88, 90, 92,
	96
};

static FILE* mid;
static char outfile[1000000];
static int drvVers;
static int romPos;
static int songNum;
static unsigned char* romData;		/*set by MP2KProc*/
static unsigned char* midData;
static unsigned char* ctrlMidData;
static unsigned long romSize;
static const char* outPath;
static long midLength;

static int midPos;
static int firstNote;
static int curInst;
static int curTrack;
/*MIDI channel of a track: channel 10 (9) is the GM drum channel, so it is skipped unless all 16 are used*/
#define MIDI_CHAN(t) ((t) < 9 ? (t) : (t) < 15 ? (t) + 1 : 9)
static int progBank;

/*Notes still sounding on the current track*/
static int pendKey[16];
static unsigned long pendEnd[16];	/*time the note stops; 0xFFFFFFFF = tied (TIE) until EOT*/
static int numPend;

static unsigned long absTime;	/*current time in the track, in ticks*/
static unsigned long lastTime;	/*time of the last event written to the MIDI track*/

/*Samples (instruments)*/
#define MP2K_MAX_LIST 4096
static unsigned long doneSamples[MP2K_MAX_LIST];	/*ROM offsets of the samples already handled*/
static int numDoneSamples;
static unsigned long doneGroups[MP2K_MAX_LIST];		/*ROM offsets of the voicegroups already scanned*/
static int numDoneGroups;
static int numWavs;									/*WAV files written*/
static char samplePath[1024];

/*SoundFont: one bank per voicegroup; the MIDI selects the song's bank*/
#define MP2K_MAX_BANKS 1024	/*128 banks per SoundFont file*/
static unsigned long sfGroups[MP2K_MAX_BANKS];
static int numSfGroups;
static int curBank;
static int curShift;
static int neoDriver;
static int neoC9;		/*MP2K "neo" variant: B6 ends the track, voice type 0x20 is reversed*/			/*voice offset of the song's voicegroup inside the bank's voicegroup*/

/*Function prototypes*/
static int MP2KCheckSize(void);
static void MP2KNoteOffsUntil(unsigned long time);
static void MP2KNoteOn(int key, int velocity, unsigned long length);
static void MP2KWriteCtrl(int ctrl, int value);
static void MP2KWriteBend(int value);
static void MP2KWriteRPN(int rpn, int value);
static void MP2KWriteMarker(int var, int value);
static void MP2KAllNotesOff(void);
void MP2KSong2mid(int songNum, unsigned long songPtr);
static int MP2KInList(const unsigned long* list, int count, unsigned long value);
static void MP2KDumpSample(unsigned long smpOfs);
static void MP2KDumpVoicegroup(unsigned long groupOfs, int numEntries, int isSub);
static int MP2KBankOf(unsigned long groupOfs);
static unsigned long MP2KJumpOfs(unsigned long pos);
static int MP2KProcMain(const ConvContext* ctx);
static void MP2KRollPitch(void);
static int bend;			/*MP2K bend, 0-127, 64 = centre*/
static int bendRange;		/*semitones*/
static int rndRange;		/*1/256 semitone; 0 = off*/
static int rndOfs;			/*the current roll, 1/256 semitone*/
static int rndBendRange;	/*MIDI bend range written while random pitch is on*/
static unsigned short rndSeed;


/*Make sure there is room for at least one more event; doubles the buffer if needed*/
static int MP2KCheckSize(void)
{
	long oldLength;

	if (midPos + 64 < (unsigned long)midLength)
	{
		return 1;
	}

	oldLength = midLength;
	midLength *= 2;
	midData = (unsigned char*)realloc(midData, midLength);
	if (midData == NULL)
	{
		printf("ERROR: Out of memory!\n");
		return 0;
	}

	/*realloc does not clear the new part, but the MIDI writing expects zeroes*/
	memset(&midData[oldLength], 0, midLength - oldLength);
	return 1;
}

/*Write note-offs for every note that stops at or before "time", earliest first*/
static void MP2KNoteOffsUntil(unsigned long time)
{
	int i;
	int next;

	while (numPend > 0)
	{
		/*Find the note that stops first*/
		next = 0;
		for (i = 1; i < numPend; i++)
		{
			if (pendEnd[i] < pendEnd[next])
			{
				next = i;
			}
		}

		if (pendEnd[next] > time)
		{
			break;
		}

		MP2KCheckSize();
		midPos = WriteNoteEventOff(midData, midPos, pendKey[next], 0, pendEnd[next] - lastTime, firstNote, MIDI_CHAN(curTrack), curInst, 0, &progBank);
		firstNote = 0;
		lastTime = pendEnd[next];

		/*Remove it from the list (move the last one into its place)*/
		numPend--;
		pendKey[next] = pendKey[numPend];
		pendEnd[next] = pendEnd[numPend];
	}
}

/*Start a note at absTime that lasts "length" ticks*/
/*m4a scales a note's amplitude linearly by its velocity and its track's volume (0-127), but
  SoundFont and General MIDI players square both (40 log10 dB curves). The square root of each
  value is written, so a player gives back the game's linear balance between tracks and notes*/
static int MP2KLinToMidi(int v)
{
	int r;
	if (v <= 0)
		return 0;
	r = (int)(sqrt(v / 127.0) * 127.0 + 0.5);
	return r > 127 ? 127 : r;
}

static void MP2KNoteOn(int key, int velocity, unsigned long length)
{
	int i;

	/*MIDI can't play the same key twice on one channel: stop the old one first*/
	for (i = 0; i < numPend; i++)
	{
		if (pendKey[i] == key)
		{
			pendEnd[i] = absTime;
		}
	}
	/*List full: stop the oldest note*/
	if (numPend == 16)
	{
		pendEnd[0] = absTime;
	}
	MP2KNoteOffsUntil(absTime);
	if (rndRange != 0)
	{
		MP2KRollPitch();
	}

	MP2KCheckSize();
	midPos = WriteNoteEventOn(midData, midPos, key, 0, absTime - lastTime, firstNote, MIDI_CHAN(curTrack), curInst, MP2KLinToMidi(velocity), &progBank);
	firstNote = 0;
	lastTime = absTime;

	pendKey[numPend] = key;
	pendEnd[numPend] = absTime + length;
	numPend++;
}

/*End of a track: release tied notes now, let the other notes finish their length*/
static void MP2KAllNotesOff(void)
{
	int i;

	for (i = 0; i < numPend; i++)
	{
		if (pendEnd[i] == 0xFFFFFFFF)
		{
			pendEnd[i] = absTime;
		}
	}
	MP2KNoteOffsUntil(0xFFFFFFFE);
}

/*Write a controller (CC) event at absTime*/
static void MP2KWriteCtrl(int ctrl, int value)
{
	MP2KCheckSize();
	midPos += WriteDeltaTime(midData, midPos, absTime - lastTime);
	lastTime = absTime;
	Write8B(&midData[midPos], 0xB0 | MIDI_CHAN(curTrack));
	Write8B(&midData[midPos + 1], ctrl);
	Write8B(&midData[midPos + 2], value < 0 ? 0 : value > 127 ? 127 : value);	/*some games use values past 127*/
	midPos += 3;
	firstNote = 1;
}

/*Write a pitch bend at absTime (MP2K: 0-127, 64 = centre)*/
static void MP2KWriteBend(int value)
{
	MP2KCheckSize();
	midPos += WriteDeltaTime(midData, midPos, absTime - lastTime);
	lastTime = absTime;
	Write8B(&midData[midPos], 0xE0 | MIDI_CHAN(curTrack));
	Write8B(&midData[midPos + 1], 0);		/*low 7 bits*/
	Write8B(&midData[midPos + 2], value < 0 ? 0 : value > 127 ? 127 : value);	/*high 7 bits*/
	midPos += 3;
	firstNote = 1;
}

/*Write a marker meta event ("MEMACC var=x val=y") at absTime*/
static void MP2KWriteMarker(int var, int value)
{
	char text[32];
	int len;

	len = snprintf(text, sizeof(text), "MEMACC var=%d val=%d", var, value);
	MP2KCheckSize();
	midPos += WriteDeltaTime(midData, midPos, absTime - lastTime);
	lastTime = absTime;
	Write8B(&midData[midPos], 0xFF);
	Write8B(&midData[midPos + 1], 0x06);
	Write8B(&midData[midPos + 2], len);
	memcpy(&midData[midPos + 3], text, len);
	midPos += 3 + len;
	firstNote = 1;
}

/*Pitch bend state of the track being converted, and neo-c9 random pitch (WarioWare: Twisted!
  and Mawaru, twisted-mp2k-c9-random-pitch.md). "C9 v" makes every later note on the track play
  up to (v + 1) * 24 / 256 semitones off its key, rolled at the note-on with the driver's LCG
  (seed * 109 + 1021). The game seeds it from its frame counter, so the converter uses a fixed
  seed and writes each roll as a pitch bend (bend range widened while it is on).*/

/*Write the track's pitch (bend plus random offset) as a full-precision pitch bend*/
static void MP2KWritePitch(void)
{
	long cents256;
	long v;

	if (rndRange == 0)
	{
		MP2KWriteBend(bend);
		return;
	}
	cents256 = (long)(bend - 64) * bendRange * 4 + rndOfs;		/*1/256 semitone*/
	v = 8192 + cents256 * 8192 / (rndBendRange * 256L);
	v = v < 0 ? 0 : v > 16383 ? 16383 : v;
	MP2KCheckSize();
	midPos += WriteDeltaTime(midData, midPos, absTime - lastTime);
	lastTime = absTime;
	Write8B(&midData[midPos], 0xE0 | MIDI_CHAN(curTrack));
	Write8B(&midData[midPos + 1], (int)(v & 0x7F));
	Write8B(&midData[midPos + 2], (int)(v >> 7));
	midPos += 3;
	firstNote = 1;
}

/*Note-on with random pitch on: roll a new offset (the driver's formula, sign on the whole
  semitones only) and write the pitch*/
static void MP2KRollPitch(void)
{
	int mag, semi;

	rndSeed = (unsigned short)(rndSeed * 109 + 1021);
	mag = (int)(((long)(rndSeed & 0x7FFF) * 2 * rndRange) >> 16);
	semi = mag >> 8;
	if (rndSeed & 0x8000)
		semi = -semi;
	rndOfs = semi * 256 + (mag & 0xFF);
	MP2KWritePitch();
}

/*C9 v: random pitch on (v > 0) or off*/
static void MP2KSetRandomPitch(int v)
{
	if (v == 0)
	{
		if (rndRange != 0)
		{
			rndRange = 0;
			rndOfs = 0;
			MP2KWriteRPN(0, bendRange);
			MP2KWriteBend(bend);
		}
		return;
	}
	rndRange = (v + 1) * 24;
	/*Wide enough for the track's own bend plus the largest roll*/
	rndBendRange = bendRange + (rndRange + 255) / 256 + 1;
	if (rndBendRange > 24)
		rndBendRange = 24;
	MP2KWriteRPN(0, rndBendRange);
	MP2KWritePitch();
}

/*Write an RPN (registered parameter) at absTime: 0 = pitch bend range, 1 = fine tuning*/
static void MP2KWriteRPN(int rpn, int value)
{
	MP2KWriteCtrl(101, 0);
	MP2KWriteCtrl(100, rpn);
	MP2KWriteCtrl(6, value);
	MP2KWriteCtrl(38, 0);
	/*Deselect the RPN again so later controllers can't change it by accident*/
	MP2KWriteCtrl(101, 127);
	MP2KWriteCtrl(100, 127);
}

/*Check whether a ROM offset is already in a list*/
static int MP2KInList(const unsigned long* list, int count, unsigned long value)
{
	int i;

	for (i = 0; i < count; i++)
	{
		if (list[i] == value)
		{
			return 1;
		}
	}
	return 0;
}

/*Write one DirectSound sample to a WAV file (once per sample)
  Sample header (16 bytes): type (16-bit), status (16-bit, 0x4000 = looped),
  pitch (32-bit, sample rate * 1024), loop start (32-bit), length (32-bit),
  then the signed 8-bit sample data*/
static void MP2KDumpSample(unsigned long smpOfs)
{
	unsigned int type;
	unsigned int status;
	unsigned long pitch;
	unsigned long loopStart;
	unsigned long length;
	unsigned long rate;
	unsigned long i;
	int loop;
	unsigned char* wavData;
	char fileName[1100];

	if (MP2KInList(doneSamples, numDoneSamples, smpOfs))
	{
		return;
	}
	if (smpOfs + 16 > romSize)
	{
		return;
	}

	type = ReadLE16(&romData[smpOfs]);
	status = ReadLE16(&romData[smpOfs + 2]);
	pitch = ReadLE32(&romData[smpOfs + 4]);
	loopStart = ReadLE32(&romData[smpOfs + 8]);
	length = ReadLE32(&romData[smpOfs + 12]);
	rate = (pitch + 512) / 1024;

	/*Compressed samples (Camelot ADPCM, Game Freak DPCM): decode to a 16-bit WAV*/
	if (rate >= 500 && rate <= 200000 && !MP2KInList(doneSamples, numDoneSamples, smpOfs) && numDoneSamples < MP2K_MAX_LIST)
	{
		short* dec;
		long n = MP2KDecodeCompressed(romData, romSize, smpOfs, &dec);
		if (n > 0)
		{
			doneSamples[numDoneSamples++] = smpOfs;
			loop = type == 1 && status == 0x4000 && loopStart < (unsigned long)n;
			snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(smpOfs));
			if (WriteWAV16(fileName, dec, (unsigned long)n, rate, loop, loopStart, (unsigned long)n - 1))
			{
				numWavs++;
			}
			free(dec);
			return;
		}
	}

	/*Ignore anything that doesn't look like a sample header*/
	if (status != 0 && status != 0x4000)
	{
		return;
	}
	if (length == 0 || length > romSize - smpOfs - 16)
	{
		return;
	}
	if (rate < 500 || rate > 200000)
	{
		return;
	}

	if (numDoneSamples >= MP2K_MAX_LIST)
	{
		printf("ERROR: Too many samples!\n");
		return;
	}
	doneSamples[numDoneSamples] = smpOfs;
	numDoneSamples++;

	if (type != 0)
	{
		printf("Sample at 0x%08lX: type %u (compressed) is not supported yet, skipped\n", OfsToPtr(smpOfs), type);
		return;
	}
	if (neoDriver && status != 0)
	{
		status = 0x4000;
	}

	loop = 0;
	if (status == 0x4000 && loopStart < length)
	{
		loop = 1;
	}

	/*Signed 8-bit (GBA) to unsigned 8-bit (WAV): flip the top bit*/
	wavData = (unsigned char*)malloc(length);
	if (wavData == NULL)
	{
		printf("ERROR: Out of memory!\n");
		return;
	}
	for (i = 0; i < length; i++)
	{
		wavData[i] = romData[smpOfs + 16 + i] ^ 0x80;
	}

	snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(smpOfs));
	if (WriteWAV8(fileName, wavData, length, rate, loop, loopStart, length - 1))
	{
		numWavs++;
	}
	free(wavData);
}

/*Scan a voicegroup (12 bytes per voice) and write every DirectSound sample in it
  Voice types: 0x00/0x08/0x10/0x18 = DirectSound (pointer to sample at +4),
  0x01-0x04/0x09-0x0C = PSG (no sample data yet), 0x40 = key split, 0x80 = drum kit.
  isSub is 1 for the voicegroup of a key split or drum kit (these can't contain more of them)*/
static void MP2KDumpVoicegroup(unsigned long groupOfs, int numEntries, int isSub)
{
	int i;
	int k;
	int maxIndex;
	unsigned long voiceOfs;
	unsigned long ptr;
	unsigned long splitOfs;
	unsigned char type;

	if (MP2KInList(doneGroups, numDoneGroups, groupOfs))
	{
		return;
	}
	if (numDoneGroups >= MP2K_MAX_LIST)
	{
		printf("ERROR: Too many voicegroups!\n");
		return;
	}
	doneGroups[numDoneGroups] = groupOfs;
	numDoneGroups++;

	for (i = 0; i < numEntries; i++)
	{
		voiceOfs = groupOfs + (i * 12);
		if (voiceOfs + 12 > romSize)
		{
			break;
		}
		type = romData[voiceOfs];

		if (type == 0x00 || type == 0x08 || type == 0x10 || type == 0x18 || type == 0x20 || type == 0x28 || type == 0x30 || type == 0x38)
		{
			/*DirectSound (0x10 = reversed, 0x20 = compressed, e.g. the Pokemon cry tables)*/
			if (ReadROMPtr(&romData[voiceOfs + 4], romSize, &ptr))
			{
				MP2KDumpSample(ptr);
			}
		}
		else if (type == 0x80 && isSub == 0)
		{
			/*Drum kit: a whole voicegroup, one voice per key*/
			if (ReadROMPtr(&romData[voiceOfs + 4], romSize, &ptr))
			{
				MP2KDumpVoicegroup(ptr, 128, 1);
			}
		}
		else if (type == 0x40 && isSub == 0)
		{
			/*Key split: a voicegroup, plus a table giving the voice for each key*/
			if (ReadROMPtr(&romData[voiceOfs + 4], romSize, &ptr) && ReadROMPtr(&romData[voiceOfs + 8], romSize, &splitOfs))
			{
				maxIndex = 0;
				for (k = 0; k < 128 && splitOfs + k < romSize; k++)
				{
					if (romData[splitOfs + k] > maxIndex && romData[splitOfs + k] < 128)
					{
						maxIndex = romData[splitOfs + k];
					}
				}
				MP2KDumpVoicegroup(ptr, maxIndex + 1, 1);
			}
		}
	}
}

/*Jump target (GOTO/PATT/REPT) read at pos. In some multi-game carts a game was relinked to its
  place in the cart but the jump targets inside its sequences were not: they still point into the
  first 8 MiB (the cart's mapper mirrors the game there). Such a target is moved into the 8 MiB
  block the sequence is in when that puts it nearer the jump.*/
static unsigned long MP2KJumpOfs(unsigned long pos)
{
	unsigned long ofs = ROMPtrToOfs(ReadLE32(&romData[pos]));
	unsigned long block = pos & ~0x7FFFFFUL;
	unsigned long alt;

	if (block != 0 && ofs < block && ofs != 0xFFFFFFFF)
	{
		alt = block | (ofs & 0x7FFFFF);
		if (alt < romSize && (alt > pos ? alt - pos : pos - alt) < pos - ofs)
		{
			return alt;
		}
	}
	return ofs;
}

/*Bank number of a voicegroup in the SoundFont (added on first use)*/
static int MP2KBankOf(unsigned long groupOfs)
{
	int i;

	curShift = 0;
	for (i = 0; i < numSfGroups; i++)
	{
		if (sfGroups[i] == groupOfs)
		{
			return i;
		}
	}
	/*Some games start songs' voicegroups at different voices of one big table:
	  reuse the bank of a voicegroup this one starts inside of*/
	for (i = 0; i < numSfGroups; i++)
	{
		if (groupOfs > sfGroups[i] && groupOfs - sfGroups[i] < 128 * 12 && (groupOfs - sfGroups[i]) % 12 == 0)
		{
			curShift = (int)((groupOfs - sfGroups[i]) / 12);
			return i;
		}
	}
	if (numSfGroups >= MP2K_MAX_BANKS)
	{
		printf("WARNING: More than %d voicegroups; voicegroup 0x%08lX uses bank 0\n", MP2K_MAX_BANKS, OfsToPtr(groupOfs));
		return 0;
	}
	sfGroups[numSfGroups] = groupOfs;
	return numSfGroups++;
}

/*Instrument (bank*128 + program) of voice v of the song's voicegroup. A voicegroup that starts
  inside a bank's group at voice curShift reaches past that bank's 128 voices: those voices go
  to the bank of the group 128 voices further on (added if needed), not wrapped back to voice 0*/
static int MP2KVoiceInst(int v)
{
	unsigned long ofs;
	int idx = curShift + v, i;

	if (idx < 128 || curBank >= numSfGroups)
	{
		return curBank * 128 + (idx & 127);
	}
	ofs = sfGroups[curBank] + (unsigned long)(idx / 128) * 128 * 12;
	for (i = 0; i < numSfGroups; i++)
	{
		if (sfGroups[i] == ofs)
		{
			return i * 128 + (idx & 127);
		}
	}
	if (numSfGroups >= MP2K_MAX_BANKS || ofs + 128 * 12 > romSize)
	{
		return curBank * 128 + (idx & 127);
	}
	sfGroups[numSfGroups] = ofs;
	return numSfGroups++ * 128 + (idx & 127);
}

/*Sennen Kazoku: its driver keeps MP2K's bytecode but has its own voicegroups: 128 pointers to
  24-byte instruments (sennen-kazoku-technical-reference.md, section 6). Each voicegroup a song
  uses is translated into an ordinary 12-byte MP2K voicegroup, written after the ROM in a copy
  of the data, so the sample dump and SoundFont code read it like any other game's.
    +0 type: 0x10/0x20/0x70 sample, 0x3n/0x4n PSG channel n, 0x50 key split, 0x60 drum kit
    +1..+4 envelope (A, D, S, R), +5 base key, +6 pan, +8 sweep (channel 1),
    +0x0C sub-voicegroup (split, kit), +0x10 key map (split), +0x14 WaveData / PSG data*/
#define SENNEN_MAX_GROUPS 64
static int sennenDriver;
static unsigned long snSrc[SENNEN_MAX_GROUPS];
static unsigned long snDst[SENNEN_MAX_GROUPS];
static int snCount;
static unsigned long snOrigSize;
static unsigned char* snBuf;

static void SennenPutPtr(unsigned char* p, unsigned long ofs)
{
	unsigned long ptr = OfsToPtr(ofs);
	p[0] = (unsigned char)ptr;
	p[1] = (unsigned char)(ptr >> 8);
	p[2] = (unsigned char)(ptr >> 16);
	p[3] = (unsigned char)(ptr >> 24);
}

/*Offset of the MP2K copy of the Sennen voicegroup at srcOfs (made on first use), or 0xFFFFFFFF*/
static unsigned long SennenGroup(unsigned long srcOfs)
{
	unsigned long dst, instOfs, dataOfs, subOfs;
	int i, v;

	for (i = 0; i < snCount; i++)
	{
		if (snSrc[i] == srcOfs)
		{
			return snDst[i];
		}
	}
	if (snCount >= SENNEN_MAX_GROUPS || srcOfs + 128 * 4 > snOrigSize)
	{
		return 0xFFFFFFFF;
	}
	dst = romSize;
	romSize += 128 * 12;
	snSrc[snCount] = srcOfs;
	snDst[snCount] = dst;
	snCount++;

	for (v = 0; v < 128; v++)
	{
		unsigned char out[12];
		const unsigned char* r;
		int type, ch;

		memset(out, 0, sizeof(out));
		out[0] = 0xFF;		/*no voice*/
		if (ReadROMPtr(&snBuf[srcOfs + v * 4], snOrigSize, &instOfs) && instOfs + 24 <= snOrigSize)
		{
			r = &snBuf[instOfs];
			type = r[0];
			ch = type & 0x0F;
			if (type == 0x10 || type == 0x20 || type == 0x70)
			{
				if (ReadROMPtr((unsigned char*)&r[0x14], snOrigSize, &dataOfs))
				{
					out[0] = 0x00;
					out[1] = r[5];
					out[3] = r[6];
					SennenPutPtr(&out[4], dataOfs);
					memcpy(&out[8], &r[1], 4);
				}
			}
			else if ((type & 0xF0) == 0x30 || (type & 0xF0) == 0x40)
			{
				if (ch >= 1 && ch <= 4 && ReadROMPtr((unsigned char*)&r[0x14], snOrigSize, &dataOfs))
				{
					out[0] = (unsigned char)ch;
					out[1] = r[5];
					out[3] = ch == 1 ? r[8] : r[6];
					if (ch == 3)
						SennenPutPtr(&out[4], dataOfs);
					else if (ch == 4)
						out[4] = (snBuf[dataOfs] >> 3) & 1;		/*NR43 width bit*/
					else
						out[4] = snBuf[dataOfs] >> 6;				/*NR11 duty bits*/
					memcpy(&out[8], &r[1], 4);
				}
			}
			else if ((type == 0x50 || type == 0x60) && ReadROMPtr((unsigned char*)&r[0x0C], snOrigSize, &subOfs))
			{
				unsigned long sub = SennenGroup(subOfs);
				if (sub != 0xFFFFFFFF)
				{
					out[0] = type == 0x50 ? 0x40 : 0x80;
					SennenPutPtr(&out[4], sub);
					if (type == 0x50 && ReadROMPtr((unsigned char*)&r[0x10], snOrigSize, &dataOfs))
						SennenPutPtr(&out[8], dataOfs);
					else if (type == 0x50)
						out[0] = 0xFF;
				}
			}
		}
		memcpy(&snBuf[dst + v * 12], out, 12);
	}
	return dst;
}

int MP2KProc(const ConvContext* ctx)
{
	int ret = MP2KProcMain(ctx);
	if (snBuf != NULL)
	{
		free(snBuf);
		snBuf = NULL;
	}
	return ret;
}

static int MP2KProcMain(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	romData = ctx->romData;
	romSize = ctx->romSize;
	outPath = ctx->outPath;
	unsigned long tableOfs;
	unsigned long songOfs;
	unsigned long groupOfs;
	size_t i;
	char sfName[512];

	/*Clear the event map: another engine may have filled it earlier in this run*/
	memset(EventMap, 0, sizeof(EventMap));
	neoDriver = program->mp2kVariant == MP2K_NEO || program->mp2kVariant == MP2K_NEO_C9;
	neoC9 = program->mp2kVariant == MP2K_NEO_C9;
	sennenDriver = program->mp2kVariant == MP2K_SENNEN;
	MP2KSF2SetNeo(neoDriver);
	snCount = 0;
	if (sennenDriver)
	{
		/*Room after the ROM for the translated voicegroups*/
		snOrigSize = romSize;
		snBuf = (unsigned char*)malloc(romSize + SENNEN_MAX_GROUPS * 128 * 12);
		if (snBuf == NULL)
		{
			printf("ERROR: Out of memory!\n");
			return -1;
		}
		memcpy(snBuf, ctx->romData, romSize);
		romData = snBuf;
		printf("MP2K variant: Sennen Kazoku driver (song list of pointers, 24-byte instruments)\n");
	}
	switch (program->mp2kVariant)
	{
	case MP2K_BITGEN:
		drvVers = MP2K_VER_BITGEN;
		printf("MP2K variant: Bit Generations driver\n");
		break;
	case MP2K_NEO:
	case MP2K_NEO_C9:
		drvVers = MP2K_VER_STD;
		printf("MP2K variant: \"neo\" driver (Metroid / WarioWare: Twisted!)\n");
		break;
	default:
		drvVers = MP2K_VER_STD;
		break;
	}

	/*Samples go in their own folder*/
	snprintf(samplePath, sizeof(samplePath), "%s/samples", outPath);
	_mkdir(samplePath);
	numDoneSamples = 0;
	numDoneGroups = 0;
	numWavs = 0;
	numSfGroups = 0;

	/*The table address in the XML is a GBA address (0x08xxxxxx); convert it to a ROM file offset*/
	tableOfs = ROMPtrToOfs(program->table);
	if (tableOfs >= romSize || program->entries * (sennenDriver ? 4 : 8) > romSize - tableOfs)
	{
		printf("ERROR: The song table at 0x%08lX is outside the data!\n", (unsigned long)program->table);
		return -1;
	}

	/*Read the song table: 8 bytes per entry (song header pointer, then player number and an unused value)*/
	for (songNum = 1; songNum <= (int)program->entries; songNum++)
	{
		romPos = tableOfs + ((songNum - 1) * (sennenDriver ? 4 : 8));

		if (ReadROMPtr(&romData[romPos], ctx->romSize, &songOfs) == 1)
		{
			printf("Song %i: header at 0x%08lX\n", songNum, OfsToPtr(songOfs));
			/*The song header has the song's voicegroup at +4*/
			curBank = 0;
			curShift = 0;
			if (songOfs + 8 <= romSize && romData[songOfs] > 0 && ReadROMPtr(&romData[songOfs + 4], romSize, &groupOfs)
				&& (!sennenDriver || (groupOfs = SennenGroup(groupOfs)) != 0xFFFFFFFF))
			{
				MP2KDumpVoicegroup(groupOfs, 128, 0);
				curBank = MP2KBankOf(groupOfs);
				if (curBank >= 128 && !midiBankSingle)
					printf("Song %i: its voicegroup is in the SoundFont ending _%d.sf2\n", songNum, curBank / 128 + 1);
			}
			MP2KSong2mid(songNum, songOfs);

		}
		else
		{
			printf("Song %i: invalid pointer 0x%08lX, skipped\n", songNum, ReadLE32(&romData[romPos]));
		}
	}

	/*Voicegroups listed in the XML (for instruments no song uses)*/
	for (i = 0; i < program->numVoicegroups; i++)
	{
		groupOfs = ROMPtrToOfs(program->voicegroups[i].addr);
		if (sennenDriver && groupOfs < snOrigSize)
			groupOfs = SennenGroup(groupOfs);
		if (groupOfs < romSize)
		{
			MP2KDumpVoicegroup(groupOfs, 128, 0);
			MP2KBankOf(groupOfs);
		}
	}
	printf("%d sample(s) written to %s\n", numWavs, samplePath);

	/*SoundFont for the MIDIs: bank n = voicegroup n*/
	/*One SoundFont holds 128 banks: with more voicegroups, banks 128-255 go in soundfont_2.sf2 and
	  so on. Their MIDIs select bank n as CC0 = n % 128 and CC32 = n / 128 (the file number - 1)*/
	/*The SoundFont is named after the ROM, then the part and program folders below it, joined
	  with "_" (Will, Dec 15 2026): "Game (U).sf2", or "Game (U)_Part 1_MP2K 2.sf2" for a ROM with
	  several parts or programs*/
	{
		size_t len = strlen(outPath), k;
		while (len > 0 && (outPath[len - 1] == '/' || outPath[len - 1] == '\\'))
			len--;
		if (len == 0 || len >= sizeof(sfName))
			snprintf(sfName, sizeof(sfName), "soundfont");
		else
		{
			for (k = 0; k < len; k++)
				sfName[k] = (outPath[k] == '/' || outPath[k] == '\\') ? '_' : outPath[k];
			sfName[len] = '\0';
		}
	}
	if (midiBankSingle && numSfGroups > 0)
	{
		char sf2Path[1100];
		snprintf(sf2Path, sizeof(sf2Path), "%s/%s.sf2", outPath, sfName);
		MP2KWriteSoundFont(romData, romSize, sfGroups, numSfGroups, 0, sf2Path, ctx->rom->name);
	}
	for (i = 0; !midiBankSingle && i * 128 < (size_t)numSfGroups; i++)
	{
		char sf2Path[1100];
		int count = numSfGroups - (int)i * 128;
		if (i == 0)
			snprintf(sf2Path, sizeof(sf2Path), "%s/%s.sf2", outPath, sfName);
		else
			snprintf(sf2Path, sizeof(sf2Path), "%s/%s_%d.sf2", outPath, sfName, (int)i + 1);
		MP2KWriteSoundFont(romData, romSize, &sfGroups[i * 128], count > 128 ? 128 : count, 0, sf2Path, ctx->rom->name);
	}

	return 1;
}

/*Convert the song data to MIDI*/
void MP2KSong2mid(int songNum, unsigned long songPtr)
{
	int trackCnt = 16;
	long midTrackBase = 0;
	unsigned int curDelay = 0;
	int ticks = 24;

	unsigned int ctrlMidPos = 0;
	long ctrlMidTrackBase = 0;

	unsigned int curNote = 0;
	int curVol = 0;
	int curNoteLen = 0;
	int lastNote = 0;

	int tempByte = 0;
	long tempPos = 0;

	long tempo = 0;

	unsigned long seqPos = 0;

	unsigned char command[4];
	unsigned char lowNibble = 0;
	unsigned char highNibble = 0;

	signed int transpose = 0;

	int timeVal = 0;

	int holdNote = 0;

	int j;
	int trackEnd;

	midPos = 0;
	ctrlMidPos = 0;
	unsigned int ctrlDelay = 0;
	unsigned int masterDelay = 0;

	int numTracks;
	int numBlocks;
	int priority;
	int reverb;
	int voicePtr;
	long trackPtrs[16];
	int songPos;
	long trackSize;
	long patReturn[3];		/*return addresses for PATT (3 levels, as in m4a)*/
	int patDepth;

	int lastCmd;
	int curVel;
	int reptCount;
	int valSize;
	int pan;
	int mod;
	int modType;
	int tune;

	int cmd;

	unsigned long ctrlLastTime;	/*time of the last event in the control track*/
	unsigned long ctrlDelta;
	int noteKey;


	midLength = 0x10000;
	midData = (unsigned char*)malloc(midLength);

	ctrlMidData = (unsigned char*)malloc(midLength);

	for (j = 0; j < midLength; j++)
	{
		midData[j] = 0;
		ctrlMidData[j] = 0;
	}

	sprintf(outfile, "%s/song%d.mid", outPath, songNum);
	if ((mid = OpenOutFile(outfile)) == NULL)
	{
		printf("ERROR: Unable to write to file song%d.mid!\n", songNum);
		return;
	}
	else
	{
		/*Write MIDI header with "MThd"*/
		WriteBE32(&ctrlMidData[ctrlMidPos], 0x4D546864);
		WriteBE32(&ctrlMidData[ctrlMidPos + 4], 0x00000006);
		ctrlMidPos += 8;

		WriteBE16(&ctrlMidData[ctrlMidPos], 0x0001);
		WriteBE16(&ctrlMidData[ctrlMidPos + 2], trackCnt + 1);
		WriteBE16(&ctrlMidData[ctrlMidPos + 4], ticks);
		ctrlMidPos += 6;

		tempo = 150;

		/*Write initial MIDI information for "control" track*/
		WriteBE32(&ctrlMidData[ctrlMidPos], 0x4D54726B);
		ctrlMidPos += 8;
		ctrlMidTrackBase = ctrlMidPos;

		/*Set channel name (blank)*/
		WriteDeltaTime(ctrlMidData, ctrlMidPos, 0);
		ctrlMidPos++;
		WriteBE16(&ctrlMidData[ctrlMidPos], 0xFF03);
		Write8B(&ctrlMidData[ctrlMidPos + 2], 0);
		ctrlMidPos += 3;

		/*Set initial tempo*/
		WriteDeltaTime(ctrlMidData, ctrlMidPos, 0);
		ctrlMidPos++;
		WriteBE24(&ctrlMidData[ctrlMidPos], 0xFF5103);
		ctrlMidPos += 3;

		WriteBE24(&ctrlMidData[ctrlMidPos], 60000000 / tempo);
		ctrlMidPos += 3;

		/*Set time signature*/
		WriteDeltaTime(ctrlMidData, ctrlMidPos, 0);
		ctrlMidPos++;
		WriteBE24(&ctrlMidData[ctrlMidPos], 0xFF5804);
		ctrlMidPos += 3;
		WriteBE32(&ctrlMidData[ctrlMidPos], 0x04021808);
		ctrlMidPos += 4;

		/*Set key signature*/
		WriteDeltaTime(ctrlMidData, ctrlMidPos, 0);
		ctrlMidPos++;
		WriteBE24(&ctrlMidData[ctrlMidPos], 0xFF5902);
		ctrlMidPos += 4;

		switch (drvVers)
		{
		case MP2K_VER_STD:
			/*Fall-through*/
		default:
			MP2K_STATUS_WAIT_MIN = 0x80;
			MP2K_STATUS_WAIT_MAX = 0xB0;
			MP2K_STATUS_NOTE_MIN = 0xD0;
			MP2K_STATUS_NOTE_MAX = 0xFF;
			EventMap[0xB1] = MP2K_EVENT_FINE;
			EventMap[0xB2] = MP2K_EVENT_GOTO;
			EventMap[0xB3] = MP2K_EVENT_PATT;
			EventMap[0xB4] = MP2K_EVENT_PEND;
			EventMap[0xB5] = MP2K_EVENT_REPT;
			EventMap[0xB9] = MP2K_EVENT_MEMACC;
			EventMap[0xBA] = MP2K_EVENT_PRIO;
			EventMap[0xBB] = MP2K_EVENT_TEMPO;
			EventMap[0xBC] = MP2K_EVENT_KEYSH;
			EventMap[0xBD] = MP2K_EVENT_VOICE;
			EventMap[0xBE] = MP2K_EVENT_VOL;
			EventMap[0xBF] = MP2K_EVENT_PAN;
			EventMap[0xC0] = MP2K_EVENT_BEND;
			EventMap[0xC1] = MP2K_EVENT_BENDR;
			EventMap[0xC2] = MP2K_EVENT_LFOS;
			EventMap[0xC3] = MP2K_EVENT_LFODL;
			EventMap[0xC4] = MP2K_EVENT_MOD;
			EventMap[0xC5] = MP2K_EVENT_MODT;
			EventMap[0xC8] = MP2K_EVENT_TUNE;
			EventMap[0xCD] = MP2K_EVENT_XCMD;
			EventMap[0xCE] = MP2K_EVENT_EOT;
			EventMap[0xCF] = MP2K_EVENT_TIE;
			break;
		}

		/*neo: B6 ends the track like FINE (then the game resumes the previous music)*/
		if (neoDriver)
		{
			EventMap[0xB6] = MP2K_EVENT_FINE;
			/*neo-c9 (WarioWare: Twisted! / Mawaru): C9 = random pitch per note, CA = random
			  pan per note (one parameter each; no song uses CA, which is skipped)*/
			if (neoC9)
			{
				EventMap[0xC9] = MP2K_EVENT_RNDPITCH;
				EventMap[0xCA] = MP2K_EVENT_PRIO;
			}
		}

		/*Sennen Kazoku: KEYSH skips its argument (no effect), and every unused command
		  (including MEMACC) ends the track*/
		if (sennenDriver)
		{
			static const unsigned char ends[] = { 0xB6, 0xB7, 0xB8, 0xB9, 0xC6, 0xC7, 0xC9, 0xCA, 0xCB, 0xCC };
			size_t k;
			for (k = 0; k < sizeof(ends); k++)
				EventMap[ends[k]] = MP2K_EVENT_FINE;
			EventMap[0xBC] = MP2K_EVENT_PRIO;
		}

		/*Bit Generations: the same commands, but the unused ones are one-byte no-ops
		  instead of ending the track (MEMACC and XCMD are handled below)*/
		if (drvVers == MP2K_VER_BITGEN)
		{
			EventMap[0xB6] = MP2K_EVENT_NOP;
			EventMap[0xB7] = MP2K_EVENT_NOP;
			EventMap[0xB8] = MP2K_EVENT_NOP;
			EventMap[0xC6] = MP2K_EVENT_NOP;
			EventMap[0xC7] = MP2K_EVENT_NOP;
			EventMap[0xC9] = MP2K_EVENT_NOP;
			EventMap[0xCA] = MP2K_EVENT_NOP;
			EventMap[0xCB] = MP2K_EVENT_NOP;
			EventMap[0xCC] = MP2K_EVENT_NOP;
		}

		for (curTrack = 0; curTrack < trackCnt; curTrack++)
		{
			trackPtrs[curTrack] = 0;
		}

		/*Get the channel info*/
		songPos = songPtr;
		numTracks = romData[songPos];
		if (numTracks > 16)
		{
			numTracks = 16;
		}
		numBlocks = romData[songPos + 1];
		priority = romData[songPos + 2];
		reverb = romData[songPos + 3];
		voicePtr = ROMPtrToOfs(ReadLE32(&romData[songPos + 4]));
		songPos += 8;

		for (curTrack = 0; curTrack < numTracks; curTrack++)
		{
			trackPtrs[curTrack] = ROMPtrToOfs(ReadLE32(&romData[songPos]));
			songPos += 4;
		}

		/*The control track is one timeline for the whole song, so this is reset once per song, not per track*/
		ctrlLastTime = 0;

		for (curTrack = 0; curTrack < trackCnt; curTrack++)
		{
			firstNote = 1;
			MP2KCheckSize();
			/*Write MIDI chunk header with "MTrk"*/
			WriteBE32(&midData[midPos], 0x4D54726B);
			midPos += 8;
			midTrackBase = midPos;

			/*First track: GS reset, then "part 10 is a normal part", so every channel plays the
			  SoundFont's banks and none is a drum channel (in a track, not the conductor track,
			  which some editors want to hold only meta events)*/
			if (curTrack == 0)
			{
				static const unsigned char gsSysex[2][12] =
				{
					{ 0x00, 0xF0, 0x0A, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41 },
					{ 0x00, 0xF0, 0x0A, 0x41, 0x10, 0x42, 0x12, 0x40, 0x10, 0x15, 0x00, 0x1B }
				};
				int s;
				for (s = 0; s < 2; s++)
				{
					memcpy(&midData[midPos], gsSysex[s], 12);
					midData[midPos + 12] = 0xF7;
					midPos += 13;
				}
			}

			/*Reset the track's state*/
			trackEnd = 0;
			curInst = MP2KVoiceInst(0);
			progBank = 0;
			curNote = 60;
			curVel = 127;
			curNoteLen = 0;
			curVol = 100;
			reptCount = 0;
			absTime = 0;
			lastTime = 0;
			numPend = 0;
			patDepth = 0;
			transpose = 0;
			lastCmd = 0;
			pan = 64;
			bend = 64;
			bendRange = 2;
			rndRange = 0;
			rndOfs = 0;
			rndSeed = (unsigned short)(0x1234 + curTrack * 0x0101);
			mod = 0;
			modType = 0;
			tune = 64;

			if (trackPtrs[curTrack] != 0)
			{
				seqPos = trackPtrs[curTrack];
				trackEnd = 0;
			}
			else
			{
				trackEnd = 1;
			}

			while (trackEnd == 0)
			{
				/*Stop if a bad pointer sent the track past the end of the ROM*/
				if (seqPos + 8 >= romSize)
				{
					printf("Song %i track %i: past the end of the ROM, track stopped\n", songNum, curTrack + 1);
					MP2KAllNotesOff();
					trackEnd = 1;
					break;
				}

				/*A byte below 0x80 repeats the last command (running status) and is its first argument*/
				if (romData[seqPos] < 0x80)
				{
					cmd = lastCmd;
				}
				else
				{
					cmd = romData[seqPos];
					seqPos++;
					if (cmd >= 0xBD)
					{
						lastCmd = cmd;
					}
				}

				/*The arguments (seqPos now points at the first one)*/
				command[0] = romData[seqPos];
				command[1] = romData[seqPos + 1];
				command[2] = romData[seqPos + 2];
				command[3] = romData[seqPos + 3];

				if (cmd < 0x80)
				{
					/*Running status with no previous command: skip the byte*/
					seqPos++;
				}

				else if (cmd >= MP2K_STATUS_WAIT_MIN && cmd <= MP2K_STATUS_WAIT_MAX)
				{
					absTime += MP2KLengths[cmd - MP2K_STATUS_WAIT_MIN];
					MP2KNoteOffsUntil(absTime);
				}

				/*Note or TIE: up to three optional values below 0x80 follow (key, velocity, gate time)*/
				else if ((cmd >= MP2K_STATUS_NOTE_MIN && cmd <= MP2K_STATUS_NOTE_MAX) || EventMap[cmd] == MP2K_EVENT_TIE)
				{
					if (EventMap[cmd] == MP2K_EVENT_TIE)
					{
						curNoteLen = 0;
					}
					else
					{
						curNoteLen = MP2KLengths[cmd - MP2K_STATUS_NOTE_MIN + 1];
					}

					if (romData[seqPos] < 0x80)
					{
						curNote = romData[seqPos];
						seqPos++;
						if (romData[seqPos] < 0x80)
						{
							curVel = romData[seqPos];
							seqPos++;
							if (romData[seqPos] < 0x80)
							{
								curNoteLen += romData[seqPos];		/*gate time: extra length for this note only*/
								seqPos++;
							}
						}
					}

					/*Transpose, and keep the key inside the MIDI range*/
					noteKey = (int)curNote + transpose;
					if (noteKey < 0)
					{
						noteKey = 0;
					}
					if (noteKey > 127)
					{
						noteKey = 127;
					}

					if (EventMap[cmd] == MP2K_EVENT_TIE)
					{
						/*Tied: lasts until EOT*/
						MP2KNoteOn(noteKey, curVel, 0xFFFFFFFF - absTime);
					}
					else
					{
						MP2KNoteOn(noteKey, curVel, curNoteLen);
					}
				}

				else if (EventMap[cmd] == MP2K_EVENT_EOT)
				{
					/*Optional key; without one, the last key is released*/
					if (romData[seqPos] < 0x80)
					{
						curNote = romData[seqPos];
						seqPos++;
					}

					noteKey = (int)curNote + transpose;
					if (noteKey < 0)
					{
						noteKey = 0;
					}
					if (noteKey > 127)
					{
						noteKey = 127;
					}

					for (j = 0; j < numPend; j++)
					{
						if (pendKey[j] == noteKey)
						{
							pendEnd[j] = absTime;
						}
					}
					MP2KNoteOffsUntil(absTime);
				}

				else if (EventMap[cmd] == MP2K_EVENT_NOP)
				{
					;
				}

				else if (EventMap[cmd] == MP2K_EVENT_FINE)
				{
					MP2KAllNotesOff();
					trackEnd = 1;
				}

				else if (EventMap[cmd] == MP2K_EVENT_GOTO)
				{
					/*A jump backwards is the song's loop: end the track there*/
					if (MP2KJumpOfs(seqPos) > seqPos)
					{
						seqPos = MP2KJumpOfs(seqPos);
					}
					else
					{
						MP2KAllNotesOff();
						trackEnd = 1;
					}
				}

				else if (EventMap[cmd] == MP2K_EVENT_PATT)
				{
					/*Call a pattern; a 4th level jumps without saving a return address (as in m4a)*/
					if (patDepth < 3)
					{
						patReturn[patDepth] = seqPos + 4;
						patDepth++;
					}
					seqPos = MP2KJumpOfs(seqPos);
				}

				else if (EventMap[cmd] == MP2K_EVENT_PEND)
				{
					/*Return from a pattern; ignored outside one*/
					if (patDepth > 0)
					{
						patDepth--;
						seqPos = patReturn[patDepth];
					}
				}

				else if (EventMap[cmd] == MP2K_EVENT_REPT)
				{
					/*Count 0 = endless loop, like GOTO*/
					if (command[0] == 0)
					{
						if (MP2KJumpOfs(seqPos + 1) > seqPos)
						{
							seqPos = MP2KJumpOfs(seqPos + 1);
						}
						else
						{
							MP2KAllNotesOff();
							trackEnd = 1;
						}
					}
					else
					{
						reptCount++;
						if (reptCount < command[0])
						{
							seqPos = MP2KJumpOfs(seqPos + 1);
						}
						else
						{
							reptCount = 0;
							seqPos += 5;
						}
					}
				}

				else if (EventMap[cmd] == MP2K_EVENT_MEMACC && drvVers == MP2K_VER_BITGEN)
				{
					/*Bit Generations: always "B9 op var val"; op is ignored and val is stored in
					  sync variable var for the game (it drives gameplay), so keep it as a marker*/
					MP2KWriteMarker(command[1], command[2]);
					seqPos += 3;
				}

				else if (EventMap[cmd] == MP2K_EVENT_MEMACC)
				{
					/*Ops 0-5 change memory; the others compare and jump (extra 4-byte pointer, not taken)*/
					if (command[0] <= 5)
					{
						seqPos += 3;
					}
					else
					{
						seqPos += 7;
					}
				}

				else if (EventMap[cmd] == MP2K_EVENT_PRIO)
				{
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_TEMPO)
				{
					tempo = command[0] * 2;
					/*Avoid "division by zero"*/
					if (tempo < 2)
					{
						tempo = 2;
					}

					/*Time since the last control-track event. Tracks are converted one after another,
					  so a tempo change in a later track that comes before the last one is put at the same time*/
					if (absTime >= ctrlLastTime)
					{
						ctrlDelta = absTime - ctrlLastTime;
						ctrlLastTime = absTime;
					}
					else
					{
						ctrlDelta = 0;
					}

					if (ctrlMidPos + 16 < 0x10000)
					{
						ctrlMidPos++;
						ctrlMidPos += WriteDeltaTime(ctrlMidData, ctrlMidPos, ctrlDelta);
						WriteBE24(&ctrlMidData[ctrlMidPos], 0xFF5103);
						ctrlMidPos += 3;
						WriteBE24(&ctrlMidData[ctrlMidPos], 60000000 / tempo);
						ctrlMidPos += 2;
					}
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_KEYSH)
				{
					transpose = (signed char)command[0];
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_VOICE)
				{
					curInst = MP2KVoiceInst(command[0]);
					firstNote = 1;
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_VOL)
				{
					curVol = command[0];
					MP2KWriteCtrl(7, MP2KLinToMidi(curVol));
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_PAN)
				{
					pan = command[0];
					MP2KWriteCtrl(10, pan);
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_BEND)
				{
					bend = command[0];
					MP2KWritePitch();
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_RNDPITCH)
				{
					MP2KSetRandomPitch(command[0]);
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_BENDR)
				{
					bendRange = command[0];
					if (rndRange != 0)
					{
						MP2KSetRandomPitch(rndRange / 24 - 1);	/*widen the range to fit*/
					}
					else
					{
						MP2KWriteRPN(0, bendRange);
					}
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_LFOS)
				{
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_LFODL)
				{
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_MOD)
				{
					/*Only vibrato (type 0) has a MIDI controller*/
					mod = command[0];
					if (modType == 0)
					{
						MP2KWriteCtrl(1, mod);
					}
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_MODT)
				{
					modType = command[0];
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_TUNE)
				{
					tune = command[0];
					MP2KWriteRPN(1, tune);
					seqPos++;
				}

				else if (EventMap[cmd] == MP2K_EVENT_XCMD)
				{
					/*Sub-command and value*/
					seqPos += 2;
				}

				/*Unused command: m4a ends the track on these*/
				else
				{
					printf("Song %i track %i: unknown command 0x%02X at 0x%08lX, track stopped\n", songNum, curTrack + 1, cmd, OfsToPtr(seqPos - 1));
					MP2KAllNotesOff();
					trackEnd = 1;
				}
			}

			/*End of track, at the track's final time*/
			MP2KCheckSize();
			if (absTime > lastTime)
			{
				midPos += WriteDeltaTime(midData, midPos, absTime - lastTime);
			}
			else
			{
				/*Notes ran on past the end: end right after the last note-off*/
				midPos += WriteDeltaTime(midData, midPos, 0);
			}
			WriteBE24(&midData[midPos], 0xFF2F00);
			midPos += 3;

			/*Calculate MIDI channel size*/
			trackSize = midPos - midTrackBase;
			WriteBE32(&midData[midTrackBase - 4], trackSize);
		}

		/*End of control track*/
		ctrlMidPos++;
		WriteBE32(&ctrlMidData[ctrlMidPos], 0xFF2F00);
		ctrlMidPos += 4;

		/*Calculate MIDI channel size*/
		trackSize = ctrlMidPos - ctrlMidTrackBase;
		WriteBE16(&ctrlMidData[ctrlMidTrackBase - 2], trackSize);

		fwrite(ctrlMidData, ctrlMidPos, 1, mid);
		fwrite(midData, midPos, 1, mid);
		free(midData);
		free(ctrlMidData);
		fclose(mid);

	}
}