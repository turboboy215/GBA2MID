/*RARE*/
/*Rare's GBA sound driver (Donkey Kong Country 1-3, Banjo-Kazooie: Grunty's Revenge, Banjo-Pilot,
  Sabre Wulf, It's Mr. Pants, Battletoads, Diddy Kong Pilot)

  The driver plays compacted Standard MIDI. A song is a 20-byte header {u32 tracks, u32 division,
  ptr track pointers, ptr program map (128 bytes: program -> instrument index, 255 = none),
  ptr instrument table}. A track is a byte stream: the low nibble of each event byte is the command,
  the high nibble the MIDI channel (the old build, variant="old", puts the channel in a byte of its
  own after the channel commands instead):
    0 tempo (24-bit LE us per quarter)   1/2/3 delta (8/16/24-bit LE ticks)   4/5 note on (key, vel)
    6 note off (key, vel)   7 controller (cc, value)   8 program   9 one byte, skipped
    A pitch bend (16-bit LE, 0-16383)   B end of track   C no operation
  Controllers: 1 vibrato depth, 7 volume, 102/103 loop start/end (per track, endless), 104 start
  marker (DKC3), 20-23 ADSR override (DKC3), 126/127 mono/poly; the others are ignored.

  Instruments (0x44 bytes): {type (0x20/0x21 sample, 0x22 rhythm set, 0x23 key split), loop mode
  (1/3 one-shot, 2/4 looped), rate at the root, root key, ptr start, loop length, ptr end (inclusive),
  ptr keymap (128 bytes), ptr zones, attack, decay, sustain, release (0-99), fine tune (cents),
  bend range (semitones), LFO speed (24-bit phase per frame), mod depth (cents at CC1 127)}.
  A key split plays zones[keymap[key]] at the played key, a rhythm set at the zone's own root.
  Bend range, LFO speed and mod depth come from the split/rhythm header, the rest from the zone.
  The envelope is linear in amplitude and steps once a frame; 0-99 rates go through a 100-byte table.
  Gain = velocity+1 x (CC7+1) x envelope, linear; output is mono.

  Output: songN.mid (the song's division, tempo corrected for the 59.73 Hz frame rate the driver
  takes for 60 Hz, velocities and CC7 mapped to SoundFont gain, bend ranges as RPN 0, loop markers),
  one SoundFont (bank 0, and bank 128 again for players that force drums on channel 10, program =
  the song's program number), the music samples in samples/ and the sound effects in sfx/ as WAV.

  Not reproduced: the 6-voice-per-channel and 8-mixed-voice limits, the DKC3 per-channel ADSR
  overrides (CC20-23), gain layers and start markers (kept as markers), the s8 output clipping.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "RARE.h"
#include "SF2.h"

#define RR_FRAME_HZ			59.7275
#define RR_INST_SIZE		0x44
#define RR_MAX_SAMPLES		8192
#define RR_LIN_TO_DB		2.5			/*a linear fall to 0 in t: a SoundFont fall that is 40 dB down at t*/

static unsigned char* rom;
static unsigned long romLen;
static int version;

/*0-99 rate -> frames (identical in every build)*/
static const unsigned char adsrRate[100] = {
	254, 230, 154, 154, 132, 132, 116, 102, 107, 92, 88, 85, 81, 78, 75, 72, 68, 63, 61, 60,
	57, 54, 53, 52, 51, 50, 48, 46, 44, 43, 42, 40, 39, 38, 37, 36, 35, 34, 33, 32,
	31, 31, 30, 29, 28, 28, 27, 26, 25, 24, 24, 23, 23, 22, 22, 21, 21, 21, 20, 20,
	19, 19, 18, 18, 17, 17, 16, 16, 15, 15, 15, 14, 14, 14, 13, 13, 12, 12, 12, 11,
	11, 10, 10, 10, 9, 9, 9, 8, 8, 8, 7, 7, 6, 6, 5, 4, 3, 2, 1, 0 };

static int Ok(unsigned long ofs, unsigned long n)
{
	return ofs < romLen && n <= romLen - ofs;
}

static unsigned int U8(unsigned long ofs)
{
	return Ok(ofs, 1) ? rom[ofs] : 0;
}

static unsigned long U32(unsigned long ofs)
{
	return Ok(ofs, 4) ? ReadLE32(&rom[ofs]) : 0;
}

static long S32(unsigned long ofs)
{
	unsigned long v = U32(ofs);
	return v >= 0x80000000UL ? -(long)(0xFFFFFFFFUL - v) - 1 : (long)v;
}

/*A ROM pointer as a file offset, or 0 if it is not one*/
static unsigned long Ptr(unsigned long ofs)
{
	unsigned long p = U32(ofs);
	if (!IsROMPtr(p))
		return 0;
	p = ROMPtrToOfs(p);
	return p < romLen ? p : 0;
}

/*Velocity+1 or CC7+1 is a linear gain out of 128: the MIDI value whose SoundFont gain matches*/
static int Level(int v)
{
	int m = (int)floor(127.0 * sqrt((v + 1) / 128.0) + 0.5);
	return m < 1 ? 1 : m > 127 ? 127 : m;
}

static void SetEventMap(void)
{
	static const unsigned char sizes[16] = { 4, 2, 3, 4, 3, 3, 3, 3, 2, 2, 3, 1, 1, 0, 0, 0 };
	static const unsigned char events[16] = {
		RARE_EVENT_TEMPO, RARE_EVENT_DELTA8, RARE_EVENT_DELTA16, RARE_EVENT_DELTA24,
		RARE_EVENT_NOTEON, RARE_EVENT_NOTEON, RARE_EVENT_NOTEOFF, RARE_EVENT_CONTROL,
		RARE_EVENT_PROGRAM, RARE_EVENT_SKIP1, RARE_EVENT_PITCHBEND, RARE_EVENT_END,
		RARE_EVENT_NOP, RARE_EVENT_INVALID, RARE_EVENT_INVALID, RARE_EVENT_INVALID };
	int i;
	for (i = 0; i < 256; i++)
		EventMap[i] = RARE_EVENT_INVALID;
	for (i = 0; i < 16; i++)
	{
		RARE_CMD_SIZE[i] = sizes[i];
		EventMap[i] = events[i];
	}
}

/*----------------------------------------------------------------------------------------------
  MIDI events*/
typedef struct
{
	unsigned long time;
	int trk, order;
	unsigned long seq;
	int len;
	unsigned char d[24];
} RrEv;

static RrEv* evs;
static unsigned long numEvs, capEvs, evSeq;

static void AddEv(int trk, unsigned long time, int order, const unsigned char* d, int len)
{
	if (numEvs >= capEvs)
	{
		unsigned long cap = capEvs ? capEvs * 2 : 16384;
		RrEv* bigger = (RrEv*)realloc(evs, cap * sizeof(RrEv));
		if (bigger == NULL)
			return;
		evs = bigger;
		capEvs = cap;
	}
	evs[numEvs].time = time;
	evs[numEvs].trk = trk;
	evs[numEvs].order = order;
	evs[numEvs].seq = evSeq++;
	evs[numEvs].len = len;
	memcpy(evs[numEvs].d, d, len);
	numEvs++;
}

static void AddShort(int trk, unsigned long time, int status, int a, int b)
{
	unsigned char e[3];
	e[0] = (unsigned char)status;
	e[1] = (unsigned char)(a & 0x7F);
	e[2] = (unsigned char)(b & 0x7F);
	AddEv(trk, time, 1, e, (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0 ? 2 : 3);
}

static void AddMarker(int trk, unsigned long time, const char* text)
{
	unsigned char e[24];
	int n = (int)strlen(text);
	if (n > 20)
		n = 20;
	e[0] = 0xFF;
	e[1] = 0x06;
	e[2] = (unsigned char)n;
	memcpy(e + 3, text, n);
	AddEv(trk, time, 1, e, n + 3);
}

static int CompareEvs(const void* a, const void* b)
{
	const RrEv* x = (const RrEv*)a;
	const RrEv* y = (const RrEv*)b;
	if (x->trk != y->trk)
		return x->trk < y->trk ? -1 : 1;
	if (x->time != y->time)
		return x->time < y->time ? -1 : 1;
	if (x->order != y->order)
		return x->order < y->order ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static int WriteVarLen(FILE* f, unsigned long v)
{
	unsigned char b[5];
	int n = 0;
	b[n++] = (unsigned char)(v & 0x7F);
	while ((v >>= 7) != 0 && n < 5)
		b[n++] = (unsigned char)(0x80 | (v & 0x7F));
	while (n > 0)
		if (fputc(b[--n], f) == EOF)
			return 0;
	return 1;
}

/*Format 1, one MIDI track per song track; each ends at its END*/
static int WriteMidi(const char* fileName, int numTrk, unsigned int division, const unsigned long* trkEnd)
{
	unsigned char head[14] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 0, 0, 0 };
	unsigned long i = 0;
	int t, ok = 1;
	FILE* f;

	qsort(evs, numEvs, sizeof(RrEv), CompareEvs);
	if ((f = OpenOutFile(fileName)) == NULL)
		return -1;
	head[11] = (unsigned char)numTrk;
	head[12] = (unsigned char)((division >> 8) & 0x7F);
	head[13] = (unsigned char)division;
	ok &= fwrite(head, 1, 14, f) == 14;
	for (t = 0; t < numTrk && ok; t++)
	{
		long lenPos, endPos;
		unsigned long last = 0;
		ok &= fwrite("MTrk\0\0\0\0", 1, 8, f) == 8;
		lenPos = ftell(f);
		for (; i < numEvs && evs[i].trk == t && ok; i++)
		{
			ok &= WriteVarLen(f, evs[i].time - last);
			last = evs[i].time;
			ok &= fwrite(evs[i].d, 1, evs[i].len, f) == (size_t)evs[i].len;
		}
		ok &= WriteVarLen(f, trkEnd[t] > last ? trkEnd[t] - last : 0) &&
			fputc(0xFF, f) != EOF && fputc(0x2F, f) != EOF && fputc(0, f) != EOF;
		endPos = ftell(f);
		fseek(f, lenPos - 4, SEEK_SET);
		fputc((int)((endPos - lenPos) >> 24) & 0xFF, f);
		fputc((int)((endPos - lenPos) >> 16) & 0xFF, f);
		fputc((int)((endPos - lenPos) >> 8) & 0xFF, f);
		fputc((int)(endPos - lenPos) & 0xFF, f);
		fseek(f, endPos, SEEK_SET);
	}
	fclose(f);
	return ok ? 1 : -1;
}

/*----------------------------------------------------------------------------------------------
  Instruments*/
static unsigned long progMap, instTable;		/*file offsets (from the first song)*/

/*The instrument a program plays, or 0*/
static unsigned long ProgInst(int prog)
{
	unsigned int idx;
	if (progMap == 0 || instTable == 0)
		return 0;
	idx = U8(progMap + (prog & 127));
	if (idx == 255)
		return 0;
	return Ptr(instTable + 4UL * idx);
}

static int InstType(unsigned long inst)
{
	return inst != 0 && Ok(inst, RR_INST_SIZE) ? (int)U32(inst) : -1;
}

/*----------------------------------------------------------------------------------------------
  Songs*/
static int ConvertSong(unsigned long song, const char* fileName)
{
	unsigned long numTrk = U32(song), division = U32(song + 4), tp = Ptr(song + 8);
	unsigned long trkEnd[16];
	int chanBend[16], chanInit[16], t;

	if (numTrk < 1 || numTrk > 16 || division < 24 || division > 0x7FFF || tp == 0)
		return 0;
	numEvs = 0;
	evSeq = 0;
	for (t = 0; t < 16; t++)
	{
		chanBend[t] = 2;
		chanInit[t] = 0;
	}
	for (t = 0; t < (int)numTrk; t++)
	{
		unsigned long p = Ptr(tp + 4UL * t), tick = 0;
		long n;
		trkEnd[t] = 0;
		if (p == 0)
			continue;
		for (n = 0; n < 1000000 && Ok(p, 1); n++)
		{
			unsigned int b = U8(p), cmd = b & 15, ch = b >> 4, size = RARE_CMD_SIZE[cmd];
			unsigned long a;
			int ev = EventMap[cmd];
			if (size == 0)
			{
				printf("WARNING: invalid command %02X in track %d at 0x%08lX\n", b, t, OfsToPtr(p));
				break;
			}
			a = p + 1;
			if (version == RARE_VER_OLD && ev >= RARE_EVENT_NOTEON && ev <= RARE_EVENT_PITCHBEND)
			{
				ch = U8(p + 1) & 15;
				a++;
				size++;
			}
			if (ev != RARE_EVENT_TEMPO && ev != RARE_EVENT_DELTA8 && ev != RARE_EVENT_DELTA16 &&
				ev != RARE_EVENT_DELTA24 && ev != RARE_EVENT_END && ev != RARE_EVENT_NOP && !chanInit[ch])
			{
				/*the driver starts every channel at volume 127, mono*/
				chanInit[ch] = 1;
				AddShort(t, tick, 0xB0 | ch, 7, Level(127));
				AddShort(t, tick, 0xB0 | ch, 10, 64);
			}
			switch (ev)
			{
			case RARE_EVENT_TEMPO:
			{
				unsigned char e[6];
				unsigned long us = U8(a) | (U8(a + 1) << 8) | ((unsigned long)U8(a + 2) << 16);
				us = (unsigned long)(us * 60.0 / RR_FRAME_HZ + 0.5);		/*the driver takes 60 frames a second*/
				if (us > 0xFFFFFF)
					us = 0xFFFFFF;
				e[0] = 0xFF;
				e[1] = 0x51;
				e[2] = 3;
				e[3] = (unsigned char)(us >> 16);
				e[4] = (unsigned char)(us >> 8);
				e[5] = (unsigned char)us;
				AddEv(t, tick, 0, e, 6);
				break;
			}
			case RARE_EVENT_DELTA8:
				tick += U8(a);
				break;
			case RARE_EVENT_DELTA16:
				tick += U8(a) | (U8(a + 1) << 8);
				break;
			case RARE_EVENT_DELTA24:
				tick += U8(a) | (U8(a + 1) << 8) | ((unsigned long)U8(a + 2) << 16);
				break;
			case RARE_EVENT_NOTEON:
				if (U8(a + 1) == 0)
					AddShort(t, tick, 0x80 | ch, U8(a), 64);
				else
					AddShort(t, tick, 0x90 | ch, U8(a), Level(U8(a + 1) & 0x7F));
				break;
			case RARE_EVENT_NOTEOFF:
				AddShort(t, tick, 0x80 | ch, U8(a), 64);
				break;
			case RARE_EVENT_CONTROL:
			{
				int cc = (int)U8(a), v = (int)U8(a + 1);
				char text[24];
				if (cc == 7)
					AddShort(t, tick, 0xB0 | ch, 7, Level(v & 0x7F));
				else if (cc == 1 || (cc >= 20 && cc <= 23) || cc == 126 || cc == 127)
					AddShort(t, tick, 0xB0 | ch, cc, v);
				else if (cc == 102 || cc == 103 || cc == 104)
				{
					AddShort(t, tick, 0xB0 | ch, cc, v);
					if (cc == 104)
						snprintf(text, sizeof(text), "startMarker %d", v);
					AddMarker(t, tick, cc == 102 ? "loopStart" : cc == 103 ? "loopEnd" : text);
				}
				break;
			}
			case RARE_EVENT_PROGRAM:
			{
				int prog = (int)U8(a) & 0x7F, range;
				unsigned long inst = ProgInst(prog);
				AddShort(t, tick, 0xB0 | ch, 0, 0);
				AddShort(t, tick, 0xB0 | ch, 32, 0);
				AddShort(t, tick, 0xC0 | ch, prog, 0);
				range = inst != 0 ? (int)U32(inst + 0x38) : chanBend[ch];
				if (range > 24)
					range = 24;
				if (range != chanBend[ch])
				{
					/*RPN 0: pitch bend range*/
					AddShort(t, tick, 0xB0 | ch, 101, 0);
					AddShort(t, tick, 0xB0 | ch, 100, 0);
					AddShort(t, tick, 0xB0 | ch, 6, range);
					AddShort(t, tick, 0xB0 | ch, 38, 0);
					AddShort(t, tick, 0xB0 | ch, 101, 127);
					AddShort(t, tick, 0xB0 | ch, 100, 127);
					chanBend[ch] = range;
				}
				break;
			}
			case RARE_EVENT_PITCHBEND:
			{
				unsigned int v = U8(a) | (U8(a + 1) << 8);
				AddShort(t, tick, 0xE0 | ch, v & 0x7F, (v >> 7) & 0x7F);
				break;
			}
			default:
				break;
			}
			if (ev == RARE_EVENT_END)
				break;
			p += size;
		}
		trkEnd[t] = tick;
	}
	return WriteMidi(fileName, (int)numTrk, (unsigned int)division, trkEnd);
}

/*----------------------------------------------------------------------------------------------
  Samples*/
typedef struct
{
	unsigned long start, len, loopStart;
	int looped;
} RrSmp;

/*The PCM of a sample instrument; 0 if it has none*/
static int SampleOf(unsigned long inst, RrSmp* s)
{
	unsigned long start = Ptr(inst + 0x10), end = Ptr(inst + 0x18), loopLen = U32(inst + 0x14);
	unsigned int mode = U32(inst + 4);
	if (start == 0 || end == 0 || end < start || end - start > 0x800000 || !Ok(start, end - start + 1))
		return 0;
	s->start = start;
	s->len = end - start + 1;
	s->looped = (mode == 2 || mode == 4) && loopLen > 0 && loopLen <= end - start;
	s->loopStart = s->looped ? end - start - loopLen : 0;
	return 1;
}

static int DumpWav(unsigned long inst, const char* fileName)
{
	RrSmp s;
	unsigned char* data;
	unsigned long k, rate = U32(inst + 8);
	int ok;
	if (!SampleOf(inst, &s) || rate == 0)
		return 0;
	data = (unsigned char*)malloc(s.len);
	if (data == NULL)
		return 0;
	for (k = 0; k < s.len; k++)
		data[k] = rom[s.start + k] ^ 0x80;
	/*the byte at the end is only an interpolation partner: the loop ends before it*/
	ok = WriteWAV8(fileName, data, s.looped ? s.len - 1 : s.len, rate, s.looped, s.loopStart, s.len - 2);
	free(data);
	return ok;
}

/*----------------------------------------------------------------------------------------------
  SoundFont*/
static unsigned long smpStart[RR_MAX_SAMPLES];
static int smpIndex[RR_MAX_SAMPLES], numSmpKeys;

static int AddSample(SF2File* sf, unsigned long inst, int* looped)
{
	RrSmp s;
	int16_t* data;
	unsigned long k, n;
	char name[32];
	int i, idx;
	if (!SampleOf(inst, &s))
		return -1;
	*looped = s.looped;
	for (i = 0; i < numSmpKeys; i++)
		if (smpStart[i] == s.start + (s.looped ? 0x80000000UL : 0) + (s.len << 1))
			return smpIndex[i];
	n = s.looped ? s.len - 1 : s.len;
	data = (int16_t*)malloc((n + 8) * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (k = 0; k < n; k++)
		data[k] = (int16_t)((signed char)rom[s.start + k] * 256);
	for (k = 0; s.looped && k < 8; k++)
		data[n + k] = data[s.loopStart + (k % (n - s.loopStart))];
	snprintf(name, sizeof(name), "Smp %08lX", OfsToPtr(s.start));
	idx = SF2AddSample(sf, name, data, s.looped ? n + 8 : n, U32(inst + 8), (int)(U32(inst + 0xC) & 0x7F), 0,
		s.looped ? s.loopStart : 0, s.looped ? n : 0);
	free(data);
	if (idx >= 0 && numSmpKeys < RR_MAX_SAMPLES)
	{
		smpStart[numSmpKeys] = s.start + (s.looped ? 0x80000000UL : 0) + (s.len << 1);
		smpIndex[numSmpKeys++] = idx;
	}
	return idx;
}

static int TimeCents(double frames)
{
	double sec = frames / RR_FRAME_HZ;
	int tc;
	if (sec <= 0.001)
		return -12000;
	tc = (int)floor(1200.0 * log(sec) / log(2.0) + 0.5);
	return tc < -12000 ? -12000 : tc > 8000 ? 8000 : tc;
}

static int Rate(unsigned long v)
{
	return adsrRate[v > 99 ? 99 : v];
}

/*One zone: keys lo-hi play sample instrument zone; head gives the vibrato; drum = play at the root*/
static int WriteZone(SF2File* sf, unsigned long zone, unsigned long head, int lo, int hi, int drum)
{
	unsigned long a = U32(zone + 0x24), d = U32(zone + 0x28), s = U32(zone + 0x2C), r = U32(zone + 0x30);
	unsigned long speed = U32(head + 0x3C), depth = U32(head + 0x40);
	long fine = S32(zone + 0x34);
	int looped = 0, idx = AddSample(sf, zone, &looped), root = (int)U32(zone + 0xC), att;
	double sus;

	if (idx < 0)
		return 0;
	if (a > 99)
		a = 99;
	if (s > 99)
		s = 99;
	SF2NewInstZone(sf);
	SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);

	/*envelope: linear in amplitude, one step a frame*/
	att = (int)((99 - a) * 32 / 99);
	SF2InstGen(sf, SF2_GEN_ATTACK_VOL, att == 0 ? -12000 : TimeCents(att + 1.0));
	sus = s * 128 / 99 / 128.0;		/*the sustain level, 1/128 steps*/
	if (sus >= 1.0)
		sus = 1.0;
	if (s * 128 / 99 == 0)
	{
		/*no sustain: the voice ends with its decay*/
		SF2InstGen(sf, SF2_GEN_DECAY_VOL, TimeCents(Rate(d) * RR_LIN_TO_DB));
		SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, 1000);
	}
	else if (sus < 1.0)
	{
		/*a linear fall to the sustain in Rate(d) frames: a SoundFont decay that reaches it then*/
		double db = -20.0 * log10(sus);
		SF2InstGen(sf, SF2_GEN_DECAY_VOL, TimeCents(Rate(d) * 100.0 / db));
		SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, (int)floor(db * 10.0 + 0.5));
	}
	SF2InstGen(sf, SF2_GEN_RELEASE_VOL, Rate(r) == 0 ? -12000 : TimeCents(Rate(r) * RR_LIN_TO_DB));

	/*vibrato: the mod wheel scales the header's depth (cents at CC1 127) at its LFO speed*/
	if (speed != 0 && depth != 0)
	{
		double hz = speed * RR_FRAME_HZ / 16777216.0;
		int c = (int)floor(1200.0 * log(hz / 8.176) / log(2.0) + 0.5);
		SF2InstGen(sf, 24, c < -16000 ? -16000 : c > 4500 ? 4500 : c);		/*freqVibLFO*/
	}
	SF2InstMod(sf, 0x0081, 6, speed != 0 ? (int)(depth > 12000 ? 12000 : depth) : 0, 0, 0);	/*CC1 -> vibLfoToPitch*/

	if (fine / 100 != 0)
		SF2InstGen(sf, SF2_GEN_COARSE_TUNE, (int)(fine / 100));
	if (fine % 100 != 0)
		SF2InstGen(sf, SF2_GEN_FINE_TUNE, (int)(fine % 100));
	if (drum)
		SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 0);
	SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, looped ? 1 : 0);
	SF2InstGen(sf, SF2_GEN_ROOT_KEY, root < 0 ? 0 : root > 127 ? 127 : root);
	SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
	return 1;
}

static void AddInstrument(SF2File* sf, unsigned long inst)
{
	int type = InstType(inst);
	if (type == RARE_INST_SAMPLE || type == RARE_INST_SAMPLE2)
		WriteZone(sf, inst, inst, 0, 127, 0);
	else if (type == RARE_INST_SPLIT || type == RARE_INST_RHYTHM)
	{
		unsigned long keymap = Ptr(inst + 0x1C), zones = Ptr(inst + 0x20);
		int key = 0;
		if (keymap == 0 || zones == 0 || !Ok(keymap, 128))
			return;
		while (key < 128)
		{
			unsigned int z = U8(keymap + key);
			int end = key;
			if (z == 255)
			{
				key++;
				continue;
			}
			/*a rhythm set gets a zone per key; a split one per run of keys*/
			while (type == RARE_INST_SPLIT && end < 127 && U8(keymap + end + 1) == z)
				end++;
			{
				unsigned long zone = Ptr(zones + 4UL * z);
				int zt = InstType(zone);
				if (zt == RARE_INST_SAMPLE || zt == RARE_INST_SAMPLE2)
					WriteZone(sf, zone, inst, key, end, type == RARE_INST_RHYTHM);
			}
			key = end + 1;
		}
	}
}

static int WriteSoundFont(const char* outPath, int* numPresets)
{
	char sfName[512], sf2Path[1100], name[32];
	size_t len, i;
	SF2File* sf;
	int p, inst, ok;
	static const char* const typeName[4] = { "Inst", "Inst", "Drums", "Split" };

	len = strlen(outPath);
	if (len == 0 || len >= sizeof(sfName))
		snprintf(sfName, sizeof(sfName), "soundfont");
	else
	{
		for (i = 0; i < len; i++)
			sfName[i] = (outPath[i] == '/' || outPath[i] == '\\') ? '_' : outPath[i];
		sfName[len] = '\0';
	}
	snprintf(sf2Path, sizeof(sf2Path), "%s/%s.sf2", outPath, sfName);
	if ((sf = SF2New(sfName)) == NULL)
		return 0;
	numSmpKeys = 0;
	*numPresets = 0;
	for (p = 0; p < 128; p++)
	{
		unsigned long in = ProgInst(p);
		int type = InstType(in);
		if (type < RARE_INST_SAMPLE || type > RARE_INST_SPLIT)
			continue;
		snprintf(name, sizeof(name), "%s %d", typeName[type - RARE_INST_SAMPLE], p);
		inst = SF2NewInstrument(sf, name);
		AddInstrument(sf, in);
		if (SF2InstZoneCount(sf, inst) == 0)
		{
			SF2DropInstrument(sf);
			continue;
		}
		SF2AddPreset(sf, name, p, 0, inst);
		SF2AddPreset(sf, name, p, 128, inst);		/*for players that force drums on channel 10*/
		(*numPresets)++;
	}
	ok = SF2Write(sf, sf2Path);
	SF2Free(sf);
	if (ok)
		printf("SoundFont: %d preset(s) written to %s\n", *numPresets, sf2Path);
	return ok;
}

/*----------------------------------------------------------------------------------------------*/
int RareProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	char path[1100], fileName[1100];
	unsigned long table, sfxTable = 0, i, k;
	int songs = 0, sfx = 0, wavs = 0, presets = 0, err = 0;

	rom = ctx->romData;
	romLen = ctx->romSize;
	version = program->rareVersion == 1 ? RARE_VER_OLD : RARE_VER_STD;
	SetEventMap();
	if (!IsROMPtr(program->table) || (table = ROMPtrToOfs(program->table)) >= romLen)
	{
		printf("ERROR: bad song table 0x%08lX!\n", (unsigned long)program->table);
		return -1;
	}
	if (program->sfxEntries > 0 && IsROMPtr(program->sfxTable))
		sfxTable = ROMPtrToOfs(program->sfxTable);
	printf("Rare driver%s: %lu song(s), %lu sound effect(s)\n", version == RARE_VER_OLD ? " (old build)" : "",
		(unsigned long)program->entries, (unsigned long)program->sfxEntries);

	/*every song shares the first song's program map and instrument table*/
	progMap = instTable = 0;
	for (i = 0; i < program->entries && progMap == 0; i++)
	{
		unsigned long song = Ptr(table + 4 * i);
		if (song != 0)
		{
			progMap = Ptr(song + 0xC);
			instTable = Ptr(song + 0x10);
		}
	}

	evs = NULL;
	numEvs = capEvs = 0;
	for (i = 0; i < program->entries; i++)
	{
		unsigned long song = Ptr(table + 4 * i);
		int r;
		if (song == 0)
			continue;
		if (Ptr(song + 0xC) != progMap || Ptr(song + 0x10) != instTable)
			printf("WARNING: song %lu has its own instruments; the SoundFont follows song 1's\n", i + 1);
		snprintf(fileName, sizeof(fileName), "%s/song%lu.mid", ctx->outPath, i + 1);
		r = ConvertSong(song, fileName);
		if (r > 0)
			songs++;
		else if (r < 0)
			err = 1;
	}
	free(evs);
	evs = NULL;

	/*music samples*/
	snprintf(path, sizeof(path), "%s/samples", ctx->outPath);
	_mkdir(path);
	{
		unsigned long done[RR_MAX_SAMPLES];
		int numDone = 0, p;
		for (p = 0; p < 128; p++)
		{
			unsigned long in = ProgInst(p), list[128];
			int type = InstType(in), n = 0, j;
			if (type == RARE_INST_SAMPLE || type == RARE_INST_SAMPLE2)
				list[n++] = in;
			else if (type == RARE_INST_SPLIT || type == RARE_INST_RHYTHM)
			{
				unsigned long keymap = Ptr(in + 0x1C), zones = Ptr(in + 0x20);
				for (k = 0; keymap != 0 && zones != 0 && k < 128; k++)
					if (U8(keymap + k) != 255)
						list[n++] = Ptr(zones + 4UL * U8(keymap + k));
			}
			for (j = 0; j < n; j++)
			{
				RrSmp s;
				int seen = 0, m;
				if (list[j] == 0 || !SampleOf(list[j], &s))
					continue;
				for (m = 0; m < numDone && !seen; m++)
					seen = done[m] == s.start;
				if (seen || numDone >= RR_MAX_SAMPLES)
					continue;
				done[numDone++] = s.start;
				snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", path, OfsToPtr(s.start));
				wavs += DumpWav(list[j], fileName);
			}
		}
	}

	/*sound effects: plain samples, played at their own rate*/
	if (sfxTable != 0)
	{
		snprintf(path, sizeof(path), "%s/sfx", ctx->outPath);
		_mkdir(path);
		for (i = 0; i < program->sfxEntries; i++)
		{
			unsigned long in = Ptr(sfxTable + 4 * i);
			if (in == 0)
				continue;
			snprintf(fileName, sizeof(fileName), "%s/sfx%lu.wav", path, i + 1);
			sfx += DumpWav(in, fileName);
		}
	}

	printf("Rare: %d song(s), %d sound effect(s), %d sample(s)\n", songs, sfx, wavs);
	if (!WriteSoundFont(ctx->outPath, &presets))
		err = 1;
	return err ? -1 : (songs + sfx > 0);
}
