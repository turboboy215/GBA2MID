/*AlphaDream (Hamtaro: Rainbow Rescue/Ham-Ham Games, Mario & Luigi: Superstar Saga, Happy Trump 20)

  AlphaDream's own sound driver (alphadream-technical-reference.md). Three revisions:
  ALPHADRM_VER_HTRR (A: Rainbow Rescue, Tottoko Hamutarou 4): notes are "len key velocity";
  ALPHADRM_VER_HTHHG (B: Ham-Ham Games, Hamuhamu Sports, Happy Trump 20): the same notes, FA = SFX priority;
  ALPHADRM_VER_MLSS (C: Mario & Luigi): notes are "len key", F1 = volume.

  The program's "table"/"entries" are the song table (u32 pointers), "sfxTable"/"sfxEntries" the
  sound effect table, "instruments" the instrument table (u16 offsets, then 8-byte key splits
  {lo, hi, u16 sample | 0x8000 fixed pitch, A, D, S, R}; the Game Boy wave patterns follow the
  last split) and "samples"/"numSamples" the sample table (u32 offsets from the table to MP2K
  WaveData headers, 0 = empty). Unlike MP2K, the PCM is unsigned 8-bit (the mixer subtracts the 0x80 bias).

  A song or sound effect is a header {u16 track mask, u16 offset per track}. Track n always plays
  channel n: 0-7 DirectSound, 8/9 square, 10 wave, 11 noise. Commands are E0-FF, everything below
  a note; a byte the driver does not know as a command is read as a note, as the driver does.

  Output, like the other engines: songN.mid (N = song table index + 1), sfx/sfxN.mid, the samples
  as WAV in samples/, and one SoundFont.
  MIDI: 48 ticks per quarter note (the driver's own ticks); the tempo is the track's SPEED (ticks
  per frame = SPEED / 75). One MIDI track and channel per driver track (channel 9 is skipped).
  Bank/program: DirectSound tracks bank 0/1 (program / 128), square tracks bank 2/3, wave 4/5,
  noise 6/7, program = program % 128. Volume (F1, rev C) is CC7 and the velocity of rev A/B is the
  note velocity, both through the sqrt map of the linear level; pan is CC10 (the driver's pan is
  reversed: 0 = right); bend (with its range, RPN 0) and detune are one pitch bend (half as deep on
  the Game Boy channels, as in the driver); the pitch LFO is CC1. Ties ("len 0") are held and a
  tied pitch change is written as note off + note on at the same tick. A looping song is written
  up to the end of its longest track's loop, with "loopStart"/"loopEnd" markers; shorter looping
  tracks keep looping until then.

  SoundFont: the samples at their own rate (key 60 = the recorded pitch; fixed-pitch splits play at
  key 60 on every key), the squares (duty), the wave patterns and noise. Sample envelopes from A
  (added per frame), S (the decay stage jumps to it) and R (linear release per frame); the Game Boy
  envelopes from the hardware steps (255 - X) >> 5.

  Not reproduced: the volume LFO, the SFX priorities, the noise pitch table.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "AlphaDrm.h"
#include "SF2.h"

#define AD_FRAME_HZ			59.7275
#define AD_PPQN				48
#define AD_DIVISOR			75
#define AD_TRACKS			12
#define AD_MAX_PROGS		256
#define AD_MAX_STEPS		200000
#define AD_PSG_AMP			3900		/*a full PSG note against a full-volume sample voice*/
#define AD_NOISE_RATE		32768
#define AD_NOISE_LEN		16384
#define AD_MAX_SAMPLES		2048
#define AD_LIN_TO_DB		2.5			/*a linear fall to 0 in t: a SoundFont fall that is 40 dB down at t*/
#define AD_BANK_SQUARE		2
#define AD_BANK_WAVE		4
#define AD_BANK_NOISE		6

static unsigned char* rom;
static unsigned long romLen;
static int drvVers;

/*file offsets of the tables*/
static unsigned long songTab, sfxTab, instTab, smpTab, waveTab;
static int numSongs, numSfx, numProgs, numSmpEntries;

/*programs used per channel kind (0 DirectSound, 1 square, 2 wave, 3 noise)*/
static unsigned char progUsed[4][AD_MAX_PROGS];

static int Ok(unsigned long ofs, unsigned long n)
{
	return ofs < romLen && n <= romLen - ofs;
}

static unsigned int U8(unsigned long ofs)
{
	return Ok(ofs, 1) ? rom[ofs] : 0;
}

static unsigned int U16(unsigned long ofs)
{
	return Ok(ofs, 2) ? ReadLE16(&rom[ofs]) : 0;
}

static unsigned long U32(unsigned long ofs)
{
	return Ok(ofs, 4) ? ReadLE32(&rom[ofs]) : 0;
}

/*Linear level 0-127 -> MIDI volume/velocity (the synthesizer squares it)*/
static int MidiLevel(int v)
{
	if (v <= 0)
		return 0;
	if (v >= 127)
		return 127;
	return (int)floor(127.0 * sqrt(v / 127.0) + 0.5);
}

static int ChannelKind(int trk)
{
	return trk < 8 ? 0 : trk < 10 ? 1 : trk - 8;
}

/*----------------------------------------------------------------------------------------------
  Tables*/

/*A WaveData header that looks valid*/
static int WaveOk(unsigned long h)
{
	unsigned long flag = U32(h), rate = U32(h + 4), ls = U32(h + 8), len = U32(h + 12);
	return Ok(h, 16) && (flag == 0 || flag == 0x40000000UL) && rate >= 1000UL * 1024 && rate <= 200000UL * 1024
		&& len > 0 && Ok(h + 16, len) && ls <= len;
}

/*Header of sample n, or 0 if none*/
static unsigned long SampleHeader(int n)
{
	unsigned long o;
	if (n < 0 || n >= numSmpEntries)
		return 0;
	o = U32(smpTab + 4UL * n);
	if (o == 0 || !WaveOk(smpTab + o))
		return 0;
	return smpTab + o;
}

static int FindTables(const GLProgram* program)
{
	unsigned int first;

	if (!IsROMPtr(program->table) || !IsROMPtr(program->instruments) || !IsROMPtr(program->sampleBase))
		return 0;
	songTab = ROMPtrToOfs(program->table);
	numSongs = (int)program->entries;
	sfxTab = IsROMPtr(program->sfxTable) ? ROMPtrToOfs(program->sfxTable) : 0;
	numSfx = sfxTab != 0 ? (int)program->sfxEntries : 0;
	instTab = ROMPtrToOfs(program->instruments);
	smpTab = ROMPtrToOfs(program->sampleBase);
	numSmpEntries = (int)program->numSamples2;

	/*the offsets come first, so the first offset gives their count*/
	first = U16(instTab);
	if (first < 4 || (first & 1) || !Ok(instTab, first))
		return 0;
	numProgs = (int)(first / 2) - 1;
	if (numProgs > AD_MAX_PROGS)
		numProgs = AD_MAX_PROGS;		/*the PROGRAM command reaches 0-255*/
	waveTab = instTab + U16(instTab + 2UL * (first / 2 - 1));
	return Ok(songTab, 4UL * numSongs) && (numSfx == 0 || Ok(sfxTab, 4UL * numSfx)) && Ok(smpTab, 4UL * numSmpEntries);
}

/*----------------------------------------------------------------------------------------------
  MIDI events*/
typedef struct
{
	unsigned long time;
	int trk, order;
	unsigned long seq;
	int len;
	unsigned char d[16];
} AdEv;

static AdEv* evs;
static unsigned long numEvs, capEvs, evSeq;

static void AddEv(int trk, unsigned long time, int order, const unsigned char* d, int len)
{
	if (numEvs >= capEvs)
	{
		unsigned long cap = capEvs ? capEvs * 2 : 16384;
		AdEv* bigger = (AdEv*)realloc(evs, cap * sizeof(AdEv));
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

static void AddShort(int trk, unsigned long time, int order, int status, int a, int b)
{
	unsigned char e[3];
	e[0] = (unsigned char)status;
	e[1] = (unsigned char)(a < 0 ? 0 : a > 127 ? 127 : a);
	e[2] = (unsigned char)(b < 0 ? 0 : b > 127 ? 127 : b);
	AddEv(trk, time, order, e, (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0 ? 2 : 3);
}

static int CompareEvs(const void* a, const void* b)
{
	const AdEv* x = (const AdEv*)a;
	const AdEv* y = (const AdEv*)b;
	if (x->trk != y->trk)
		return x->trk < y->trk ? -1 : 1;
	if (x->time != y->time)
		return x->time < y->time ? -1 : 1;
	if (x->order != y->order)
		return x->order < y->order ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static int lastSpeed;

/*SPEED: ticks per frame = speed / 75, 48 ticks a quarter note*/
static void AddTempo(unsigned long time, int speed)
{
	unsigned char e[6];
	unsigned long us;
	if (speed <= 0 || speed == lastSpeed)
		return;
	lastSpeed = speed;
	us = (unsigned long)(1e6 * AD_PPQN * AD_DIVISOR / (speed * AD_FRAME_HZ) + 0.5);
	e[0] = 0xFF;
	e[1] = 0x51;
	e[2] = 3;
	e[3] = (unsigned char)(us >> 16);
	e[4] = (unsigned char)(us >> 8);
	e[5] = (unsigned char)us;
	AddEv(0, time, 1, e, 6);
}

/*Marker meta event on the conductor track*/
static void AddMarker(unsigned long time, const char* text)
{
	unsigned char e[16];
	int n = (int)strlen(text);
	e[0] = 0xFF;
	e[1] = 0x06;
	e[2] = (unsigned char)n;
	memcpy(e + 3, text, n);
	AddEv(0, time, 2, e, n + 3);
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

/*Format 1: the conductor, then tracks 1..numTrk*/
static int WriteMidi(const char* fileName, int numTrk)
{
	unsigned char hdr[14] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 0, 0, AD_PPQN };
	unsigned long i = 0;
	int t, ok = 1;
	FILE* f;

	qsort(evs, numEvs, sizeof(AdEv), CompareEvs);
	if ((f = OpenOutFile(fileName)) == NULL)
		return -1;
	hdr[11] = (unsigned char)(numTrk + 1);
	ok &= fwrite(hdr, 1, 14, f) == 14;
	for (t = 0; t <= numTrk && ok; t++)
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
		ok &= WriteVarLen(f, 0) && fputc(0xFF, f) != EOF && fputc(0x2F, f) != EOF && fputc(0, f) != EOF;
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
  Sequencer*/
typedef struct
{
	int driverTrk, trk, midi, kind;
	int prog, vol, pan, bendRange, bend, detune;
	int lfoDepth, lfoOn;
	int key;				/*sounding MIDI key or -1*/
	int tie;				/*flag 0x40: a tie is held*/
	int restFollows;		/*flag 0x20: a rest byte follows each note*/
	unsigned char counters[4];
} AdTrack;

static AdTrack tr[AD_TRACKS];
static const int midiChan[AD_TRACKS] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12 };

static void SetEventMap(void)
{
	int i;
	memset(EventMap, 0, sizeof(EventMap));
	ALPHADRM_STATUS_NOTE_MIN = 0x00;
	ALPHADRM_STATUS_NOTE_MAX = 0xDF;
	EventMap[0xE0] = ALPHADRM_EVENT_PITCH_LFO;
	EventMap[0xE1] = ALPHADRM_EVENT_PITCH_LFO_SWITCH;
	EventMap[0xE2] = ALPHADRM_EVENT_PITCH_LFO_SWITCH;
	EventMap[0xE3] = ALPHADRM_EVENT_VOL_LFO;
	EventMap[0xE4] = ALPHADRM_EVENT_VOL_LFO_SWITCH;
	EventMap[0xE5] = ALPHADRM_EVENT_VOL_LFO_SWITCH;
	for (i = 0xE8; i <= 0xEB; i++)
		EventMap[i] = ALPHADRM_EVENT_LOOPA;
	for (i = 0xEC; i <= 0xEF; i++)
		EventMap[i] = ALPHADRM_EVENT_LOOPB;
	EventMap[0xF0] = ALPHADRM_EVENT_PROG_CHANGE;
	if (drvVers == ALPHADRM_VER_MLSS)
		EventMap[0xF1] = ALPHADRM_EVENT_VOL;		/*rev A/B: F1 is read as a note*/
	EventMap[0xF2] = ALPHADRM_EVENT_PAN;
	EventMap[0xF3] = ALPHADRM_EVENT_TUNING;
	EventMap[0xF4] = ALPHADRM_EVENT_BEND_RANGE;
	EventMap[0xF5] = ALPHADRM_EVENT_BEND;
	EventMap[0xF6] = ALPHADRM_EVENT_REST;
	EventMap[0xF7] = ALPHADRM_EVENT_NOTE_OFF;
	EventMap[0xF8] = ALPHADRM_EVENT_JUMP;
	EventMap[0xF9] = ALPHADRM_EVENT_SPEED;
	if (drvVers == ALPHADRM_VER_HTHHG)
		EventMap[0xFA] = ALPHADRM_EVENT_SFX_PRIORITY;
	EventMap[0xFF] = ALPHADRM_EVENT_STOP;
}

static void EmitProgram(AdTrack* t, unsigned long time)
{
	static const int base[4] = { 0, AD_BANK_SQUARE, AD_BANK_WAVE, AD_BANK_NOISE };
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 0, base[t->kind] + (t->prog >> 7));
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 32, 0);
	AddShort(t->trk, time, 1, 0xC0 | t->midi, t->prog & 127, 0);
	if (t->prog < AD_MAX_PROGS)
		progUsed[t->kind][t->prog] = 1;
}

/*The bend range written to RPN 0 (at least 1, so a detune can be written)*/
static int RpnRange(const AdTrack* t)
{
	return t->bendRange > 0 ? t->bendRange : 1;
}

static void EmitBendRange(AdTrack* t, unsigned long time)
{
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 101, 0);
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 100, 0);
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 6, RpnRange(t));
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 38, 0);
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 101, 127);
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 100, 127);
}

/*pitch (8.8 semitones) = bend * range * 2 + detune on DirectSound, bend * range + detune on the PSG*/
static void EmitBend(AdTrack* t, unsigned long time)
{
	unsigned char e[3];
	double semis = ((t->kind == 0 ? 2.0 : 1.0) * t->bend * t->bendRange + t->detune) / 256.0;
	int v = (int)floor(semis / RpnRange(t) * 8192.0 + 0.5) + 8192;
	v = v < 0 ? 0 : v > 16383 ? 16383 : v;
	e[0] = (unsigned char)(0xE0 | t->midi);
	e[1] = (unsigned char)(v & 0x7F);
	e[2] = (unsigned char)(v >> 7);
	AddEv(t->trk, time, 1, e, 3);
}

/*Pitch LFO depth in 1/256 semitone; CC1 127 = 50 cents*/
static void EmitLfo(AdTrack* t, unsigned long time)
{
	int v = t->lfoOn ? (int)floor(t->lfoDepth * 100.0 / 256.0 * 127.0 / 50.0 + 0.5) : 0;
	AddShort(t->trk, time, 1, 0xB0 | t->midi, 1, v > 127 ? 127 : v);
}

static void TrackInit(AdTrack* t, int n, int trk)
{
	memset(t, 0, sizeof(*t));
	t->driverTrk = n;
	t->trk = trk;
	t->midi = midiChan[n];
	t->kind = ChannelKind(n);
	t->vol = 200;
	t->pan = 0x7F;
	t->bendRange = 2;
	t->key = -1;
	AddShort(t->trk, 0, 0, 0xB0 | t->midi, 7, drvVers == ALPHADRM_VER_MLSS ? MidiLevel(t->vol / 2) : 127);
	AddShort(t->trk, 0, 0, 0xB0 | t->midi, 10, 127 - t->pan / 2);
	AddShort(t->trk, 0, 0, 0xB0 | t->midi, 1, 0);
	EmitBendRange(t, 0);
	EmitBend(t, 0);
	EmitProgram(t, 0);
}

static void KeyOff(AdTrack* t, unsigned long time)
{
	if (t->key >= 0)
		AddShort(t->trk, time, 2, 0x80 | t->midi, t->key, 0);		/*same order as note on: a tie changed at once keeps its on before its off*/
	t->key = -1;
}

static void KeyOn(AdTrack* t, unsigned long time, int key, int vel)
{
	KeyOff(t, time);
	AddShort(t->trk, time, 2, 0x90 | t->midi, key, vel);
	t->key = key;
}

/*Walk one track. stopAt = 0: until END or the first jump back to played data (the loop);
  returns its length and in *looped whether it loops. stopAt > 0: play (looping) up to stopAt.
  emit = 0 only measures.*/
static unsigned long WalkTrack(AdTrack* t, unsigned long start, unsigned long stopAt, int emit, int* looped,
	unsigned long* loopTick)
{
	unsigned long p = start, tick = 0;
	unsigned char* seen;
	unsigned long* when;
	int steps;
	const int velNotes = drvVers != ALPHADRM_VER_MLSS;

	*looped = 0;
	seen = (unsigned char*)calloc(1, 0x10000);
	when = (unsigned long*)malloc(0x80000UL * sizeof(unsigned long));
	if (seen == NULL || when == NULL)
	{
		free(seen);
		free(when);
		return 0;
	}
	for (steps = 0; steps < AD_MAX_STEPS && Ok(p, 1); steps++)
	{
		unsigned int c = U8(p);
		unsigned int ev = c >= 0xE0 ? EventMap[c] : ALPHADRM_EVENT_UNKNOWN0;

		if (stopAt > 0 && tick >= stopAt)
			break;
		if (p - start < 0x80000UL && !(seen[(p - start) >> 3] & (1 << ((p - start) & 7))))
		{
			seen[(p - start) >> 3] |= (unsigned char)(1 << ((p - start) & 7));
			when[p - start] = tick;
		}
		switch (ev)
		{
		case ALPHADRM_EVENT_STOP:
			goto finished;

		case ALPHADRM_EVENT_JUMP:
		{
			unsigned long target = p + 3 + (short)U16(p + 1);
			if (target >= start && target - start < 0x80000UL &&
				(seen[(target - start) >> 3] & (1 << ((target - start) & 7))))
			{
				if (!*looped && loopTick != NULL)
					*loopTick = when[target - start];
				*looped = 1;
				if (stopAt == 0)
					goto finished;
			}
			p = target;
			break;
		}

		case ALPHADRM_EVENT_LOOPA:
		case ALPHADRM_EVENT_LOOPB:
		{
			int n = (int)U8(p + 1), off = (short)U16(p + 2), i = c & 3;
			p += 4;
			t->counters[i]++;
			if (ev == ALPHADRM_EVENT_LOOPA)
			{
				if (t->counters[i] > n)
					p += off;
				else
					t->counters[i] = 0;
			}
			else if (t->counters[i] <= n)
			{
				p += off;
				t->counters[i] = 0;
			}
			break;
		}

		case ALPHADRM_EVENT_PITCH_LFO:
			t->lfoDepth = (int)U8(p + 1);
			if (emit && t->lfoOn)
				EmitLfo(t, tick);
			p += 4;
			break;
		case ALPHADRM_EVENT_PITCH_LFO_SWITCH:
			t->lfoOn = c == 0xE1;
			if (emit)
				EmitLfo(t, tick);
			p++;
			break;
		case ALPHADRM_EVENT_VOL_LFO:
			p += 4;
			break;
		case ALPHADRM_EVENT_VOL_LFO_SWITCH:
			p++;
			break;

		case ALPHADRM_EVENT_PROG_CHANGE:
			t->prog = (int)U8(p + 1);
			if (emit)
				EmitProgram(t, tick);
			p += 2;
			break;
		case ALPHADRM_EVENT_VOL:
			t->vol = (int)U8(p + 1);
			if (emit)
				AddShort(t->trk, tick, 1, 0xB0 | t->midi, 7, MidiLevel(t->vol / 2));
			p += 2;
			break;
		case ALPHADRM_EVENT_PAN:
			t->pan = (int)U8(p + 1);
			if (emit)
				AddShort(t->trk, tick, 1, 0xB0 | t->midi, 10, 127 - t->pan / 2);
			p += 2;
			break;
		case ALPHADRM_EVENT_TUNING:
			t->detune = (signed char)U8(p + 1);
			if (emit)
				EmitBend(t, tick);
			p += 2;
			break;
		case ALPHADRM_EVENT_BEND_RANGE:
			t->bendRange = (int)U8(p + 1);
			if (emit)
			{
				EmitBendRange(t, tick);
				EmitBend(t, tick);
			}
			p += 2;
			break;
		case ALPHADRM_EVENT_BEND:
			t->bend = (signed char)U8(p + 1);
			if (emit)
				EmitBend(t, tick);
			p += 2;
			break;
		case ALPHADRM_EVENT_REST:
			tick += U8(p + 1);
			p += 2;
			break;
		case ALPHADRM_EVENT_NOTE_OFF:
			/*notes end by themselves after their length and ties are not released here, so in
			  the data this changes nothing (the rest byte follows only a released note)*/
			p++;
			break;
		case ALPHADRM_EVENT_SPEED:
			if (emit)
				AddTempo(tick, (int)U8(p + 1));
			p += 2;
			break;
		case ALPHADRM_EVENT_SFX_PRIORITY:
			p += 2;
			break;

		default:
		{
			/*a note: len key [velocity] [extra]*/
			int len = (int)c, keyByte = (int)U8(p + 1), key = keyByte & 0x7F, vel = 127;
			unsigned long extra = 0;
			p += 2;
			if (velNotes)
			{
				t->vol = (int)U8(p);
				vel = MidiLevel(t->vol / 2);
				p++;
			}
			if (vel < 1)
				vel = 1;
			if (len == 0)
			{
				/*tie: a held note, or a legato pitch change*/
				if (emit && (!t->tie || t->key != key))
					KeyOn(t, tick, key, vel);
				t->tie = 1;
				if (keyByte & 0x80)
					extra = U8(p++);
				tick += extra;
			}
			else
			{
				if (keyByte & 0x80)
					t->restFollows = 1;
				if (emit && (!t->tie || t->key != key))
					KeyOn(t, tick, key, vel);
				t->tie = 0;
				tick += len;
				if (emit)
					KeyOff(t, stopAt > 0 && tick > stopAt ? stopAt : tick);
				if (t->restFollows)
					tick += U8(p++);
			}
			break;
		}
		}
	}
finished:
	if (stopAt > 0 && tick > stopAt)
		tick = stopAt;
	if (emit)
		KeyOff(t, tick);
	free(seen);
	free(when);
	return tick;
}

/*Convert the sound whose header is at file offset h; returns 1 written, 0 nothing, -1 error*/
static int ConvertSound(unsigned long h, const char* fileName)
{
	unsigned int mask = U16(h);
	unsigned long trackOfs[AD_TRACKS], len[AD_TRACKS], loopAt[AD_TRACKS], songEnd = 0, loopStart = 0;
	int looped[AD_TRACKS], n, numTrk = 0, used = 0, anyLoop = 0;

	if (mask == 0 || (mask >> AD_TRACKS) != 0)
		return 0;
	for (n = 0; n < AD_TRACKS; n++)
		if (mask & (1u << n))
		{
			trackOfs[n] = h + U16(h + 2 + 2UL * used++);
			if (!Ok(trackOfs[n], 1))
				return 0;
		}

	/*first pass: the length of each track up to its loop or end*/
	for (n = 0; n < AD_TRACKS; n++)
		if (mask & (1u << n))
		{
			memset(&tr[n], 0, sizeof(tr[n]));
			tr[n].kind = ChannelKind(n);
			loopAt[n] = 0;
			len[n] = WalkTrack(&tr[n], trackOfs[n], 0, 0, &looped[n], &loopAt[n]);
			if (len[n] > songEnd || (len[n] == songEnd && looped[n] && !anyLoop))
			{
				songEnd = len[n];
				loopStart = loopAt[n];
				anyLoop = looped[n];
			}
		}

	numEvs = 0;
	evSeq = 0;
	lastSpeed = -1;
	for (n = 0; n < AD_TRACKS; n++)
		if (mask & (1u << n))
		{
			int lp;
			TrackInit(&tr[n], n, ++numTrk);
			if (looped[n] && songEnd > 0)
				WalkTrack(&tr[n], trackOfs[n], songEnd, 1, &lp, NULL);
			else
				WalkTrack(&tr[n], trackOfs[n], 0, 1, &lp, NULL);
		}
	if (lastSpeed < 0)
		AddTempo(0, 120);		/*the driver's default SPEED*/
	if (anyLoop)
	{
		AddMarker(loopStart, "loopStart");
		AddMarker(songEnd, "loopEnd");
	}
	return WriteMidi(fileName, numTrk);
}

/*----------------------------------------------------------------------------------------------
  Samples and SoundFont*/
static unsigned long smpKey[AD_MAX_SAMPLES];
static int smpIndex[AD_MAX_SAMPLES], numSmp;

static int FindSmp(unsigned long key)
{
	int i;
	for (i = 0; i < numSmp; i++)
		if (smpKey[i] == key)
			return smpIndex[i];
	return -2;
}

static int KeepSmp(unsigned long key, int idx)
{
	if (idx >= 0 && numSmp < AD_MAX_SAMPLES)
	{
		smpKey[numSmp] = key;
		smpIndex[numSmp++] = idx;
	}
	return idx;
}

static unsigned long SampleRate(unsigned long h)
{
	return (U32(h + 4) + 512) / 1024;
}

static int DumpSample(unsigned long h, const char* samplePath)
{
	unsigned long len = U32(h + 12), ls = U32(h + 8), k;
	int looped = U32(h) == 0x40000000UL && ls < len;
	unsigned char* data;
	char fileName[1100];
	int ok;

	data = (unsigned char*)malloc(len);
	if (data == NULL)
		return 0;
	for (k = 0; k < len; k++)
		data[k] = rom[h + 16 + k];		/*the driver's samples are unsigned 8-bit*/
	snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(h));
	ok = WriteWAV8(fileName, data, len, SampleRate(h), looped, ls, len - 1);
	free(data);
	return ok;
}

static int PcmSample(SF2File* sf, unsigned long h, int* looped)
{
	unsigned long len = U32(h + 12), ls = U32(h + 8), k;
	int16_t* data;
	char name[32];
	int idx;

	*looped = U32(h) == 0x40000000UL && ls < len;
	if ((idx = FindSmp(h)) != -2)
		return idx;
	data = (int16_t*)malloc((len + 8) * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (k = 0; k < len; k++)
		data[k] = (int16_t)(((int)rom[h + 16 + k] - 128) * 256);
	for (k = 0; *looped && k < 8; k++)
		data[len + k] = data[ls + (k % (len - ls))];
	snprintf(name, sizeof(name), "Smp %08lX", OfsToPtr(h));
	idx = SF2AddSample(sf, name, data, *looped ? len + 8 : len, SampleRate(h), 60, 0, *looped ? ls : 0, len);
	free(data);
	return KeepSmp(h, idx);
}

static int SquareSample(SF2File* sf, int duty)
{
	static const int high[4] = { 4, 8, 16, 24 };
	int16_t data[128];
	char name[32];
	int i, idx;
	if ((idx = FindSmp(0xF0000000UL | (unsigned long)duty)) != -2)
		return idx;
	for (i = 0; i < 128; i++)
		data[i] = (int16_t)((i % 32) < high[duty & 3] ? AD_PSG_AMP : -AD_PSG_AMP);
	snprintf(name, sizeof(name), "Square %d", duty & 3);
	return KeepSmp(0xF0000000UL | (unsigned long)duty, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

static int WaveSample(SF2File* sf, int w)
{
	unsigned long wave = waveTab + 16UL * w;
	int16_t data[128];
	char name[32];
	int i, j, idx;
	if (!Ok(wave, 16))
		return -1;
	if ((idx = FindSmp(0xE0000000UL | (unsigned long)w)) != -2)
		return idx;
	for (i = 0; i < 4; i++)
		for (j = 0; j < 32; j++)
		{
			int n = j & 1 ? U8(wave + j / 2) & 15 : U8(wave + j / 2) >> 4;
			data[i * 32 + j] = (int16_t)((2 * n - 15) * AD_PSG_AMP / 15);
		}
	snprintf(name, sizeof(name), "Wave %d", w);
	return KeepSmp(0xE0000000UL | (unsigned long)w, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

static int NoiseSample(SF2File* sf)
{
	int16_t* data;
	unsigned int lfsr = 0x7FFF;
	double freq = 524288.0 / 2 / 16, phase = 0.0;
	int i, idx;
	if ((idx = FindSmp(0xD0000000UL)) != -2)
		return idx;
	data = (int16_t*)malloc(AD_NOISE_LEN * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (i = 0; i < AD_NOISE_LEN; i++)
	{
		phase += freq / AD_NOISE_RATE;
		while (phase >= 1.0)
		{
			int bit = (lfsr ^ (lfsr >> 1)) & 1;
			phase -= 1.0;
			lfsr = (lfsr >> 1) | (bit << 14);
		}
		data[i] = (int16_t)((lfsr & 1) ? -AD_PSG_AMP : AD_PSG_AMP);
	}
	idx = SF2AddSample(sf, "Noise", data, AD_NOISE_LEN, AD_NOISE_RATE, 60, 0, 0, AD_NOISE_LEN);
	free(data);
	return KeepSmp(0xD0000000UL, idx);
}

static int TimeCents(double sec)
{
	int tc;
	if (sec <= 0.001)
		return -12000;
	tc = (int)floor(1200.0 * log(sec) / log(2.0) + 0.5);
	return tc < -12000 ? -12000 : tc > 8000 ? 8000 : tc;
}

static int SustainCb(double level)
{
	if (level <= 0.0)
		return 1000;
	level = -200.0 * log10(level);
	return level < 0 ? 0 : level > 1000 ? 1000 : (int)floor(level + 0.5);
}

typedef struct
{
	double attack, decay, release;
	int sustain;		/*centibels*/
} AdEnv;

/*DirectSound: env starts at A and adds A a frame up to 255, then jumps to S; release takes R a frame*/
static void SampleEnvelope(int a, int s, int r, AdEnv* env)
{
	env->attack = a >= 255 || a == 0 ? 0.0 : (255.0 / a - 1.0) / AD_FRAME_HZ;
	env->sustain = SustainCb(s / 255.0);
	env->decay = 1.0 / AD_FRAME_HZ;
	if (r == 0)
		env->release = 20.0;		/*the voice never fades*/
	else
		env->release = (s > 0 ? s : 255) / (double)r / AD_FRAME_HZ * AD_LIN_TO_DB;
}

/*Game Boy: hardware envelope steps (255 - X) >> 5 (0 = no envelope), 1/64 s each per volume level*/
static void PsgEnvelope(int a, int d, int s, int r, AdEnv* env)
{
	int sa = (255 - a) >> 5, sd = (255 - d) >> 5, sr = (255 - r) >> 5;
	double level = s / 256.0;
	env->attack = a >= 255 ? 0.0 : sa * 15 / 64.0;
	env->sustain = sd > 0 ? SustainCb(level) : 0;
	env->decay = sd > 0 ? sd * 15 * (1.0 - level) / 64.0 * AD_LIN_TO_DB : 0.0;
	env->release = sr > 0 ? sr * 15 * (sd > 0 ? level : 1.0) / 64.0 * AD_LIN_TO_DB : 0.005;
}

/*The key splits of program p for channel kind k*/
static int AddProgramZones(SF2File* sf, int k, int p)
{
	unsigned long e = instTab + U16(instTab + 2UL * p), end = instTab + U16(instTab + 2UL * (p + 1));
	int zones = 0;

	for (; e + 8 <= end && Ok(e, 8); e += 8)
	{
		int lo = (int)U8(e), hi = (int)U8(e + 1), field = (int)U16(e + 2);
		int a = (int)U8(e + 4), d = (int)U8(e + 5), s = (int)U8(e + 6), r = (int)U8(e + 7);
		int idx, looped = 1, root = 60, fixed = 0;
		AdEnv env;

		if (lo > 127 || hi > 127 || lo > hi)
			continue;
		if (k == 0)
		{
			unsigned long h = SampleHeader(field & 0x7FFF);
			if (h == 0)
				continue;
			idx = PcmSample(sf, h, &looped);
			fixed = (field & 0x8000) != 0;
			SampleEnvelope(a, s, r, &env);
		}
		else
		{
			if (k == 1)
			{
				idx = SquareSample(sf, field & 3);
				root = 69;
			}
			else if (k == 2)
			{
				idx = WaveSample(sf, field & 0xFF);
				root = 69 + 12;		/*the wave channel sounds an octave under the squares*/
			}
			else
				idx = NoiseSample(sf);
			PsgEnvelope(a, d, s, r, &env);
		}
		if (idx < 0)
			continue;
		SF2NewInstZone(sf);
		SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);
		SF2InstGen(sf, SF2_GEN_ATTACK_VOL, TimeCents(env.attack));
		SF2InstGen(sf, SF2_GEN_DECAY_VOL, TimeCents(env.decay));
		SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, env.sustain);
		SF2InstGen(sf, SF2_GEN_RELEASE_VOL, TimeCents(env.release));
		if (fixed)
			SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 0);		/*every key plays the sample at its own pitch*/
		else if (k == 3)
			SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 50);
		SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, looped ? 1 : 0);
		SF2InstGen(sf, SF2_GEN_ROOT_KEY, root);
		SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
		zones++;
	}
	return zones;
}

static int WriteSoundFont(const char* outPath, int* numPresets)
{
	static const char* const kindName[4] = { "Prog", "Square", "Wave", "Noise" };
	static const int base[4] = { 0, AD_BANK_SQUARE, AD_BANK_WAVE, AD_BANK_NOISE };
	char sfName[512], sf2Path[1100], name[32];
	size_t len, i;
	SF2File* sf;
	int k, p, inst, ok;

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
	numSmp = 0;
	*numPresets = 0;

	for (k = 0; k < 4; k++)
		for (p = 0; p < numProgs; p++)
		{
			if (!progUsed[k][p])
				continue;
			snprintf(name, sizeof(name), "%s %d", kindName[k], p);
			inst = SF2NewInstrument(sf, name);
			AddProgramZones(sf, k, p);
			if (SF2InstZoneCount(sf, inst) == 0)
			{
				SF2DropInstrument(sf);
				continue;
			}
			SF2AddPreset(sf, name, p & 127, base[k] + (p >> 7), inst);
			(*numPresets)++;
		}
	ok = SF2Write(sf, sf2Path);
	SF2Free(sf);
	if (ok)
		printf("SoundFont: %d preset(s) written to %s\n", *numPresets, sf2Path);
	return ok;
}

int AlphaDrmProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	static const char* const revName[4] = { "", "rev A, Rainbow Rescue build", "rev B, Ham-Ham Games build",
		"rev C, Mario & Luigi build" };
	char samplePath[1100], sfxPath[1100], fileName[1100];
	int i, songs = 0, sfx = 0, wavs = 0, presets = 0, err = 0;

	rom = ctx->romData;
	romLen = ctx->romSize;
	drvVers = program->alphaDrmVersion;
	if (drvVers < ALPHADRM_VER_HTRR || drvVers > ALPHADRM_VER_MLSS)
		drvVers = ALPHADRM_VER_MLSS;
	if (!FindTables(program))
	{
		printf("ERROR: AlphaDream sound tables (songs 0x%08lX, instruments 0x%08lX, samples 0x%08lX) are not valid!\n",
			(unsigned long)program->table, (unsigned long)program->instruments, (unsigned long)program->sampleBase);
		return -1;
	}
	printf("AlphaDream driver (%s): %d song(s), %d sound effect(s), %d program(s), %d sample slot(s)\n",
		revName[drvVers], numSongs, numSfx, numProgs, numSmpEntries);
	SetEventMap();
	memset(progUsed, 0, sizeof(progUsed));

	evs = NULL;
	numEvs = capEvs = 0;
	for (i = 0; i < numSongs; i++)
	{
		unsigned long ptr = U32(songTab + 4UL * i);
		int r;
		if (!IsROMPtr(ptr))
			continue;
		snprintf(fileName, sizeof(fileName), "%s/song%d.mid", ctx->outPath, i + 1);
		r = ConvertSound(ROMPtrToOfs(ptr), fileName);
		if (r > 0)
			songs++;
		else if (r < 0)
			err = 1;
	}
	if (numSfx > 0)
	{
		snprintf(sfxPath, sizeof(sfxPath), "%s/sfx", ctx->outPath);
		_mkdir(sfxPath);
		for (i = 0; i < numSfx; i++)
		{
			unsigned long ptr = U32(sfxTab + 4UL * i);
			int r;
			if (!IsROMPtr(ptr))
				continue;
			snprintf(fileName, sizeof(fileName), "%s/sfx%d.mid", sfxPath, i + 1);
			r = ConvertSound(ROMPtrToOfs(ptr), fileName);
			if (r > 0)
				sfx++;
			else if (r < 0)
				err = 1;
		}
	}
	free(evs);
	evs = NULL;

	/*samples, once each*/
	snprintf(samplePath, sizeof(samplePath), "%s/samples", ctx->outPath);
	_mkdir(samplePath);
	for (i = 0; i < numSmpEntries; i++)
	{
		unsigned long h = SampleHeader(i);
		int k, seen = 0;
		if (h == 0)
			continue;
		for (k = 0; k < i && !seen; k++)
			seen = SampleHeader(k) == h;
		if (!seen)
			wavs += DumpSample(h, samplePath);
	}

	printf("AlphaDream: %d song(s), %d sound effect(s), %d sample(s)\n", songs, sfx, wavs);
	if (!WriteSoundFont(ctx->outPath, &presets))
		err = 1;
	return err ? -1 : (songs + sfx > 0);
}
