/*Nintendo (Sakura Momoko no UkiUki Carnival)

  The sound driver of Sakura Momoko no UkiUki Carnival (sakura-ukiuki-technical-reference.md).
  Not MP2K: up to 12 byte-code tracks a sound, 4 players, 4 PSG channels and up to 8 sample voices.
  Track bytes: 00-4B a note (MIDI key = byte + 33), then optional velocity 4C-6B (0-31) and length
  bytes 6C-A7 that add up; another note byte right after is a chord. A8-E3 wait, F0-FF commands
  (tempo, program, bank, pan, bend, volume, loop start/end, end).

  The program gives the song table (52-byte entries: player, volume, 12 track pointers) and its
  size, the 12 instrument banks of 64 eight-byte instruments, the drum instruments and kits, the
  volume envelopes, the sample pointers, the PSG waves and the noise register table.

  Output, like the other engines: songN.mid for the music (player 0), sfx/sfxN.mid for the other
  sounds (N = the sound id), the samples as WAV in samples/, and one SoundFont.
  MIDI bank = the driver's bank (0-11), program = its program (0-63).

  MIDI: 24 ticks per quarter note. The tempo (F0) is the BPM at 60 frames a second (x 59.7275/60 on
  hardware) and belongs to each track: the times of all tracks are taken in frames and set on the
  tempo map of the first track. Velocity (0-31), volume (CC7) and the song volume (CC11) are linear
  in the driver and go through the sqrt map; pan (CC10) and pitch bend (range = the instrument's
  bend range) are converted. A program change silences the track's notes; a PSG note ends the one
  before it on the same Game Boy channel. Looping tracks are written up to where the longest loop
  ends (shorter loops repeat), like the other engines.

  SoundFont: the samples at their own rate (from the per-rate tune bytes) and root key, fixed-rate
  samples at the output rate, the squares (duty), the waves and the noise (rendered per key from
  the driver's register table). The volume envelopes are linear attack, decay, sustain and
  release ramps in frames.

  Not reproduced: the pitch envelopes, the square-1 sweep, the 7-step pan of the mixer.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "Sakura.h"
#include "SF2.h"

#define SAK_FRAME_HZ		59.7275
#define SAK_PPQN			24
#define SAK_TRACKS			12
#define SAK_BANKS			12
#define SAK_PROGS			64
#define SAK_MAX_NOTES		200000
#define SAK_MAX_SAMPLES		1024
#define SAK_PSG_AMP			8300		/*a full PSG note (volume 15, PSG at 50 %) against a full sample voice*/
#define SAK_NOISE_RATE		32768
#define SAK_NOISE_LEN		16384
#define SAK_MAX_FRAMES		(60.0 * 60 * 20)	/*20 minutes*/

static unsigned char* rom;
static unsigned long romLen;
static int drvVers;
static unsigned long songTab, instTab, drumInstTab, drumKitTab, envTab, smpTab, waveTab, noiseTab;
static int numSongs, numSmps, outRate;

static const int rates[5] = { 10512, 13379, 15768, 18157, 21024 };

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

static unsigned long Ptr(unsigned long ofs)
{
	unsigned long p = U32(ofs);
	return IsROMPtr(p) ? ROMPtrToOfs(p) : romLen;
}

static int MidiLevel(double v)
{
	if (v <= 0.0)
		return 0;
	if (v >= 1.0)
		return 127;
	return (int)floor(127.0 * sqrt(v) + 0.5);
}

static void SetEventMap(void)
{
	int b;
	memset(EventMap, 0, sizeof(EventMap));
	SAKURA_NOTE_MIN = 0x00;
	SAKURA_NOTE_MAX = 0x4B;
	SAKURA_NOTE_LEN_MIN = 0x6C;
	SAKURA_NOTE_LEN_MAX = 0xA7;
	for (b = 0; b < 256; b++)
	{
		if (b <= 0x4B)
			EventMap[b] = SAKURA_EVENT_NOTE;
		else if (b <= 0x6B)
			EventMap[b] = SAKURA_EVENT_VELOCITY;
		else if (b <= 0x83)
			EventMap[b] = SAKURA_EVENT_LEN_SHORT;
		else if (b <= 0xA7)
			EventMap[b] = SAKURA_EVENT_LEN_LONG;
		else if (b <= 0xBF)
			EventMap[b] = SAKURA_EVENT_WAIT_SHORT;
		else if (b <= 0xE3)
			EventMap[b] = SAKURA_EVENT_WAIT_LONG;
		else
			EventMap[b] = SAKURA_EVENT_NOP;
	}
	EventMap[0xF0] = SAKURA_EVENT_TEMPO;
	EventMap[0xF1] = SAKURA_EVENT_PROGRAM;
	EventMap[0xF2] = SAKURA_EVENT_BANK;
	EventMap[0xF3] = SAKURA_EVENT_PAN;
	EventMap[0xF5] = SAKURA_EVENT_BEND;
	EventMap[0xF6] = SAKURA_EVENT_VOL;
	EventMap[0xF8] = SAKURA_EVENT_LOOP_START;
	EventMap[0xF9] = SAKURA_EVENT_LOOP_END;
	EventMap[0xFF] = SAKURA_EVENT_END;
}

/*----------------------------------------------------------------------------------------------
  Events in frames (all tracks), then MIDI ticks on the first track's tempo map*/
typedef struct
{
	double frame;
	int trk, order;
	unsigned long seq;
	unsigned long tick;
	int len;
	unsigned char d[8];
} SakEv;

typedef struct
{
	double start, end;
	int trk, midi, key, vel, psg;
} SakNote;

typedef struct
{
	double frame, tick;
	int tempo;
} SakTempo;

static SakEv* evs;
static unsigned long numEvs, capEvs, evSeq;
static SakNote* notes;
static unsigned long numNotes;
static SakTempo tmap[4096];
static int numTempo;

static void AddEv(int trk, double frame, int order, const unsigned char* d, int len)
{
	if (numEvs >= capEvs)
	{
		unsigned long cap = capEvs ? capEvs * 2 : 16384;
		SakEv* bigger = (SakEv*)realloc(evs, cap * sizeof(SakEv));
		if (bigger == NULL)
			return;
		evs = bigger;
		capEvs = cap;
	}
	evs[numEvs].frame = frame;
	evs[numEvs].trk = trk;
	evs[numEvs].order = order;
	evs[numEvs].seq = evSeq++;
	evs[numEvs].tick = 0;
	evs[numEvs].len = len;
	memcpy(evs[numEvs].d, d, len);
	numEvs++;
}

static void AddShort(int trk, double frame, int order, int status, int a, int b)
{
	unsigned char e[3];
	e[0] = (unsigned char)status;
	e[1] = (unsigned char)(a < 0 ? 0 : a > 127 ? 127 : a);
	e[2] = (unsigned char)(b < 0 ? 0 : b > 127 ? 127 : b);
	AddEv(trk, frame, order, e, (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0 ? 2 : 3);
}

static unsigned long FrameToTick(double f)
{
	int i = 0;
	while (i + 1 < numTempo && tmap[i + 1].frame <= f + 1e-6)
		i++;
	if (numTempo == 0)
		return (unsigned long)floor(f + 0.5);
	return (unsigned long)floor(tmap[i].tick + (f - tmap[i].frame) * tmap[i].tempo / 150.0 + 0.5);
}

static int CompareEvs(const void* a, const void* b)
{
	const SakEv* x = (const SakEv*)a;
	const SakEv* y = (const SakEv*)b;
	if (x->trk != y->trk)
		return x->trk < y->trk ? -1 : 1;
	if (x->tick != y->tick)
		return x->tick < y->tick ? -1 : 1;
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

static int WriteMidi(const char* fileName, const int* used)
{
	unsigned char hdr[14] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 0, 0, SAK_PPQN };
	unsigned long i = 0;
	int t, numTrk = 0, ok = 1;
	FILE* f;

	for (t = 0; t < SAK_TRACKS; t++)
		numTrk += used[t] != 0;
	for (i = 0; i < numEvs; i++)
		evs[i].tick = FrameToTick(evs[i].frame);
	qsort(evs, numEvs, sizeof(SakEv), CompareEvs);
	if ((f = OpenOutFile(fileName)) == NULL)
		return -1;
	hdr[11] = (unsigned char)(numTrk + 1);
	ok &= fwrite(hdr, 1, 14, f) == 14;
	i = 0;
	for (t = 0; t <= SAK_TRACKS && ok; t++)
	{
		long lenPos, endPos;
		unsigned long last = 0;
		if (t > 0 && !used[t - 1])
			continue;
		ok &= fwrite("MTrk\0\0\0\0", 1, 8, f) == 8;
		lenPos = ftell(f);
		while (i < numEvs && evs[i].trk < t)
			i++;
		for (; i < numEvs && evs[i].trk == t && ok; i++)
		{
			ok &= WriteVarLen(f, evs[i].tick - last);
			last = evs[i].tick;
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
  Instruments*/

/*Instrument record (8 bytes) of a bank and program*/
static unsigned long InstRecord(int bank, int prog)
{
	return instTab + 512UL * (bank % SAK_BANKS) + 8UL * (prog & 63);
}

static int InstType(unsigned long rec)
{
	return (int)(U8(rec) & 7);
}

/*The drum-kit entry a raw key selects: {kind, program, bank, -}, by octave from key 3*/
static unsigned long KitEntry(int kit, int key)
{
	int o = 0, n = key - 3;
	while (n > 11)
	{
		n -= 12;
		if (++o > 5)
			o = 0;
	}
	return drumKitTab + 24UL * kit + 4UL * o;
}

/*Resolve a note: the instrument that plays (8-byte record) and the raw key it plays at;
  returns 0 if silent. *pan: the drum's own pan, or -1*/
static int Resolve(unsigned long rec, int key, unsigned long* out, int* outKey, int* pan)
{
	*pan = -1;
	*out = rec;
	*outKey = key;
	if (InstType(rec) == 7)
	{
		unsigned long e = KitEntry((int)(U16(rec) >> 3), key);
		int n = key - 3;
		while (n > 11)
			n -= 12;
		if (key < 3)
			return 0;
		if (U8(e) == 0)
			*out = InstRecord((int)U8(e + 2), (int)U8(e + 1));
		else if (U8(e) == 1)
		{
			*out = drumInstTab + 96UL * U8(e + 1) + 8UL * n;
			*outKey = (int)U8(*out + 6) - 0x21;
			*pan = (int)U8(*out + 7);
		}
		else
			return 0;
		if (InstType(*out) == 7)
			return 0;
	}
	return InstType(*out) != 0;
}

/*----------------------------------------------------------------------------------------------
  Sequencer*/
typedef struct
{
	unsigned long ptr, loop;
	double frame;
	int tempo, bank, prog, vol, pan, bend, vel, gate, midi;
	unsigned long inst;
	unsigned long firstNote;	/*notes of this track start here (for the program-change cut)*/
} SakTrack;

static const int midiOrder[SAK_TRACKS] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12 };
static double stopFrame, loopFrame;

static void AddNote(SakTrack* t, int trk, int key, double frames)
{
	unsigned long rec;
	int outKey, pan, type;
	if (t->vel == 0 || numNotes >= SAK_MAX_NOTES)
		return;
	if (!Resolve(t->inst, key, &rec, &outKey, &pan))
		return;
	type = InstType(rec);
	notes[numNotes].start = t->frame;
	notes[numNotes].end = t->frame + frames;
	notes[numNotes].trk = trk;
	notes[numNotes].midi = t->midi;
	notes[numNotes].key = key + 33;
	notes[numNotes].vel = t->vel;
	notes[numNotes].psg = type >= 1 && type <= 4 ? type : 0;
	numNotes++;
}

static void EmitProgram(SakTrack* t, int trk)
{
	AddShort(trk, t->frame, 1, 0xB0 | t->midi, 0, t->bank);
	AddShort(trk, t->frame, 1, 0xB0 | t->midi, 32, 0);
	AddShort(trk, t->frame, 1, 0xC0 | t->midi, t->prog, 0);
	/*bend range: the instrument's*/
	AddShort(trk, t->frame, 1, 0xB0 | t->midi, 101, 0);
	AddShort(trk, t->frame, 1, 0xB0 | t->midi, 100, 0);
	AddShort(trk, t->frame, 1, 0xB0 | t->midi, 6, (int)U8(t->inst + 4));
	AddShort(trk, t->frame, 1, 0xB0 | t->midi, 38, 0);
	AddShort(trk, t->frame, 1, 0xB0 | t->midi, 101, 127);
	AddShort(trk, t->frame, 1, 0xB0 | t->midi, 100, 127);
}

/*Run track trk from ptr; returns 1 if it reached its loop end, 0 if it ended*/
static int RunTrack(int trk, unsigned long ptr, int songVol, int conductor)
{
	SakTrack t;
	int steps, looped = 0;

	memset(&t, 0, sizeof(t));
	t.ptr = ptr;
	t.tempo = 150;
	t.vol = 0x7F;
	t.pan = 0x3F;
	t.inst = InstRecord(0, 0);
	t.midi = midiOrder[trk];
	t.firstNote = numNotes;
	AddShort(trk + 1, 0, 0, 0xB0 | t.midi, 7, MidiLevel(1.0));
	AddShort(trk + 1, 0, 0, 0xB0 | t.midi, 10, t.pan);
	AddShort(trk + 1, 0, 0, 0xB0 | t.midi, 11, MidiLevel(songVol / 127.0));
	EmitProgram(&t, trk + 1);
	if (conductor)
	{
		numTempo = 1;
		tmap[0].frame = 0;
		tmap[0].tick = 0;
		tmap[0].tempo = 150;
	}

	for (steps = 0; steps < 2000000; steps++)
	{
		unsigned int b;
		int ticks = 0;
		if (!Ok(t.ptr, 1) || t.frame > SAK_MAX_FRAMES)
			break;
		if (stopFrame > 0 && t.frame >= stopFrame - 1e-6)
			break;
		b = U8(t.ptr++);
		switch (EventMap[b])
		{
		case SAKURA_EVENT_NOTE:
			/*a note, its modifiers, and more notes of a chord*/
			for (;;)
			{
				int key = (int)b, len = 0;
				unsigned int m;
				while (Ok(t.ptr, 1))
				{
					m = U8(t.ptr);
					if (EventMap[m] == SAKURA_EVENT_VELOCITY)
						t.vel = (int)(m - 0x4C);
					else if (EventMap[m] == SAKURA_EVENT_LEN_SHORT)
						len += (int)(m - 0x6B);
					else if (EventMap[m] == SAKURA_EVENT_LEN_LONG)
						len += (int)(m - 0x77) * 2;
					else
						break;
					t.ptr++;
				}
				if (len > 0)
					t.gate = len;
				AddNote(&t, trk, key, (t.gate > 0 ? t.gate : 1) * 150.0 / t.tempo);
				if (!Ok(t.ptr, 1) || EventMap[U8(t.ptr)] != SAKURA_EVENT_NOTE)
					break;
				b = U8(t.ptr++);
			}
			break;
		case SAKURA_EVENT_WAIT_SHORT:
			ticks = (int)(b - 0xA7);
			break;
		case SAKURA_EVENT_WAIT_LONG:
			ticks = (int)(b - 0xB3) * 2;
			break;
		case SAKURA_EVENT_TEMPO:
			t.tempo = (int)U8(t.ptr++);
			t.tempo = t.tempo < 0x1F ? 0x1F : t.tempo > 0xFA ? 0xFA : t.tempo;
			if (conductor && numTempo < 4096)
			{
				SakTempo* last = &tmap[numTempo - 1];
				double tick = last->tick + (t.frame - last->frame) * last->tempo / 150.0;
				if (t.frame - last->frame < 1e-6)
					numTempo--;
				tmap[numTempo].frame = t.frame;
				tmap[numTempo].tick = tick;
				tmap[numTempo].tempo = t.tempo;
				numTempo++;
			}
			break;
		case SAKURA_EVENT_PROGRAM:
		{
			unsigned long n;
			t.prog = (int)(U8(t.ptr++) & 63);
			t.inst = InstRecord(t.bank, t.prog);
			for (n = t.firstNote; n < numNotes; n++)		/*the track's notes stop*/
				if (notes[n].end > t.frame)
					notes[n].end = t.frame;
			EmitProgram(&t, trk + 1);
			break;
		}
		case SAKURA_EVENT_BANK:
			t.bank = (int)(U8(t.ptr++) % SAK_BANKS);
			break;
		case SAKURA_EVENT_PAN:
			t.pan = (int)U8(t.ptr++);
			AddShort(trk + 1, t.frame, 1, 0xB0 | t.midi, 10, t.pan);
			break;
		case SAKURA_EVENT_BEND:
		{
			unsigned char e[3];
			int v = 8192 + (signed char)U8(t.ptr++) * 64;
			v = v < 0 ? 0 : v > 16383 ? 16383 : v;
			e[0] = (unsigned char)(0xE0 | t.midi);
			e[1] = (unsigned char)(v & 0x7F);
			e[2] = (unsigned char)(v >> 7);
			AddEv(trk + 1, t.frame, 1, e, 3);
			break;
		}
		case SAKURA_EVENT_VOL:
			t.vol = (int)U8(t.ptr++);
			AddShort(trk + 1, t.frame, 1, 0xB0 | t.midi, 7, MidiLevel(t.vol / 127.0));
			break;
		case SAKURA_EVENT_LOOP_START:
			t.loop = t.ptr;
			break;
		case SAKURA_EVENT_LOOP_END:
			if (t.loop == 0)
				goto ended;
			if (stopFrame <= 0)
			{
				looped = 1;
				goto ended;
			}
			t.ptr = t.loop;
			break;
		case SAKURA_EVENT_END:
			goto ended;
		default:
			break;
		}
		if (ticks > 0)
			t.frame += ticks * 150.0 / t.tempo;
	}
ended:
	if (looped && t.frame > loopFrame)
		loopFrame = t.frame;
	return looped;
}

static int ConvertSound(int num, const char* outPath)
{
	unsigned long e = songTab + 52UL * num;
	int player = (signed char)U8(e), songVol = (int)U8(e + 1), used[SAK_TRACKS], k, pass;
	unsigned long n;
	char fileName[1100];

	if (player < 0)
		return 0;
	for (k = 0; k < SAK_TRACKS; k++)
		used[k] = IsROMPtr(U32(e + 4 + 4 * k)) && Ok(ROMPtrToOfs(U32(e + 4 + 4 * k)), 1);
	for (k = 0; k < SAK_TRACKS && !used[k]; k++)
		;
	if (k == SAK_TRACKS)
		return 0;

	stopFrame = 0;
	loopFrame = 0;
	for (pass = 0; pass < 2; pass++)
	{
		int first = 1;
		numEvs = 0;
		evSeq = 0;
		numNotes = 0;
		numTempo = 0;
		for (k = 0; k < SAK_TRACKS; k++)
			if (used[k])
			{
				RunTrack(k, ROMPtrToOfs(U32(e + 4 + 4 * k)), songVol, first);
				first = 0;
			}
		if (pass == 0)
		{
			if (loopFrame <= 0)
				break;
			stopFrame = loopFrame;
		}
	}
	stopFrame = 0;

	/*a note ends at the loop end (the song's end), at the next one of the same key on its track, or on the same Game Boy channel*/
	for (n = 0; n < numNotes; n++)
	{
		unsigned long m;
		if (loopFrame > 0 && notes[n].end > loopFrame)
			notes[n].end = loopFrame;
		for (m = 0; m < numNotes; m++)
		{
			if (m == n || notes[m].start < notes[n].start || notes[m].start >= notes[n].end)
				continue;
			if (notes[m].start == notes[n].start && m < n)
				continue;
			if ((notes[m].trk == notes[n].trk && notes[m].key == notes[n].key) ||
				(notes[n].psg && notes[m].psg == notes[n].psg && m != n))
				notes[n].end = notes[m].start;
		}
	}
	for (n = 0; n < numNotes; n++)
	{
		unsigned long t0 = FrameToTick(notes[n].start), t1 = FrameToTick(notes[n].end);
		if (t1 <= t0)
			continue;
		AddShort(notes[n].trk + 1, notes[n].start, 2, 0x90 | notes[n].midi, notes[n].key, MidiLevel(notes[n].vel / 31.0));
		AddShort(notes[n].trk + 1, notes[n].end, 0, 0x80 | notes[n].midi, notes[n].key, 0);
	}
	/*the conductor: the first track's tempos*/
	for (k = 0; k < numTempo; k++)
	{
		unsigned char m[6];
		unsigned long us = (unsigned long)(3.6e9 / (tmap[k].tempo * SAK_FRAME_HZ) + 0.5);
		m[0] = 0xFF;
		m[1] = 0x51;
		m[2] = 3;
		m[3] = (unsigned char)(us >> 16);
		m[4] = (unsigned char)(us >> 8);
		m[5] = (unsigned char)us;
		AddEv(0, tmap[k].frame, 0, m, 6);
	}
	if (player == 0)
		snprintf(fileName, sizeof(fileName), "%s/song%d.mid", outPath, num + 1);
	else
		snprintf(fileName, sizeof(fileName), "%s/sfx/sfx%d.mid", outPath, num + 1);
	return WriteMidi(fileName, used);
}

/*----------------------------------------------------------------------------------------------
  Samples and SoundFont*/
static unsigned long smpKey[SAK_MAX_SAMPLES];
static int smpIndex[SAK_MAX_SAMPLES], numSmp;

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
	if (idx >= 0 && numSmp < SAK_MAX_SAMPLES)
	{
		smpKey[numSmp] = key;
		smpIndex[numSmp++] = idx;
	}
	return idx;
}

/*Sample header: u32 loop start (= end: one-shot), u32 end, s8 tune[5], s8 root, PCM.
  (The reference has the first two the other way round: every one-shot sample has both equal.)
  The native rate is the output rate whose tune is 0 (else from the 15768 Hz tune)*/
static int SampleRate(unsigned long h)
{
	int r;
	for (r = 0; r < 5; r++)
		if (U8(h + 8 + r) == 0)
			return rates[r];
	return (int)floor(15768.0 * pow(2.0, (signed char)U8(h + 10) / 96.0) + 0.5);
}

static unsigned long SampleHeader(int idx)
{
	if (idx < 0 || idx >= numSmps)
		return romLen;
	return Ptr(smpTab + 4UL * idx);
}

static int HeaderOk(unsigned long h)
{
	return Ok(h, 14) && U32(h + 4) > 0 && U32(h + 4) < 0x1000000 && U32(h) <= U32(h + 4) && Ok(h + 14, U32(h + 4));
}

static int DumpSample(unsigned long h, const char* samplePath)
{
	unsigned long len = U32(h + 4), ls = U32(h), k;
	unsigned char* data;
	char fileName[1100];
	int ok;

	data = (unsigned char*)malloc(len);
	if (data == NULL)
		return 0;
	for (k = 0; k < len; k++)
		data[k] = rom[h + 14 + k] ^ 0x80;
	snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(h));
	ok = WriteWAV8(fileName, data, len, (unsigned long)SampleRate(h), ls < len, ls, len - 1);
	free(data);
	return ok;
}

static int PcmSample(SF2File* sf, unsigned long h, int fixed, int* looped)
{
	unsigned long len = U32(h + 4), ls = U32(h), k, key = h | (fixed ? 0x80000000UL : 0);
	int16_t* data;
	char name[32];
	int idx;

	*looped = ls < len;
	if ((idx = FindSmp(key)) != -2)
		return idx;
	data = (int16_t*)malloc((len + 8) * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (k = 0; k < len; k++)
		data[k] = (int16_t)((signed char)rom[h + 14 + k] * 256);
	for (k = 0; *looped && k < 8; k++)
		data[len + k] = data[ls + (k % (len - ls))];
	snprintf(name, sizeof(name), "Smp %08lX%s", OfsToPtr(h), fixed ? " F" : "");
	idx = SF2AddSample(sf, name, data, *looped ? len + 8 : len, (uint32_t)(fixed ? outRate : SampleRate(h)),
		60, 0, *looped ? ls : 0, len);
	free(data);
	return KeepSmp(key, idx);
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
		data[i] = (int16_t)((i % 32) < high[duty & 3] ? SAK_PSG_AMP : -SAK_PSG_AMP);
	snprintf(name, sizeof(name), "Square %d", duty & 3);
	return KeepSmp(0xF0000000UL | (unsigned long)duty, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

static int WaveSample(SF2File* sf, int w)
{
	unsigned long wave = waveTab + 16UL * w;
	int16_t data[128];
	char name[32];
	int i, j, idx;
	if ((idx = FindSmp(0xE0000000UL | (unsigned long)w)) != -2)
		return idx;
	for (i = 0; i < 4; i++)
		for (j = 0; j < 32; j++)
		{
			int n = j & 1 ? U8(wave + j / 2) & 15 : U8(wave + j / 2) >> 4;
			data[i * 32 + j] = (int16_t)((2 * n - 15) * SAK_PSG_AMP / 15);
		}
	snprintf(name, sizeof(name), "Wave %d", w);
	return KeepSmp(0xE0000000UL | (unsigned long)w, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

/*Noise of NR43 table entry n (0-35), 15- or 7-bit*/
static int NoiseSample(SF2File* sf, int n, int shortLfsr)
{
	unsigned long key = 0xD0000000UL | ((unsigned long)shortLfsr << 8) | (unsigned long)n;
	int nr43 = (int)U8(noiseTab + n), r = nr43 & 7, s = nr43 >> 4, i, idx;
	double freq = 524288.0 / (r ? r : 0.5) / (double)(2UL << s), phase = 0.0;
	unsigned int lfsr = 0x7FFF;
	int16_t* data;
	char name[32];

	if ((idx = FindSmp(key)) != -2)
		return idx;
	data = (int16_t*)malloc(SAK_NOISE_LEN * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (i = 0; i < SAK_NOISE_LEN; i++)
	{
		phase += freq / SAK_NOISE_RATE;
		while (phase >= 1.0)
		{
			int bit = (lfsr ^ (lfsr >> 1)) & 1;
			phase -= 1.0;
			lfsr = (lfsr >> 1) | (bit << 14);
			if (shortLfsr)
				lfsr = (lfsr & ~0x40u) | (bit << 6);
		}
		data[i] = (int16_t)((lfsr & 1) ? -SAK_PSG_AMP : SAK_PSG_AMP);
	}
	snprintf(name, sizeof(name), "Noise %02X%s", nr43, shortLfsr ? " 7" : "");
	idx = SF2AddSample(sf, name, data, SAK_NOISE_LEN, SAK_NOISE_RATE, 60, 0, 0, SAK_NOISE_LEN);
	free(data);
	return KeepSmp(key, idx);
}

static int TimeCents(double sec)
{
	int tc;
	if (sec <= 0.001)
		return -12000;
	tc = (int)floor(1200.0 * log(sec) / log(2.0) + 0.5);
	return tc < -12000 ? -12000 : tc > 8000 ? 8000 : tc;
}

#define SAK_LIN_TO_DB	2.5		/*a linear fall to 0 in t: a SoundFont fall 40 dB down at t*/

/*Volume envelope word: A, D, S, R (6 bits each, lengths 0x3F - x frames), release level, mode*/
static void AddEnvelope(SF2File* sf, int envIdx)
{
	unsigned long w = U32(envTab + 4UL * envIdx);
	int a = (int)(w & 63), d = (int)((w >> 6) & 63), s = (int)((w >> 12) & 63), r = (int)((w >> 18) & 63);
	double attack = (a == 0 || a == 63) ? 0.0 : (63 - a) / SAK_FRAME_HZ;
	double decay = (63 - d) / SAK_FRAME_HZ, release = (63 - r) / SAK_FRAME_HZ;
	int sus = s == 0 ? 1000 : (int)floor(-200.0 * log10(s / 64.0) + 0.5);

	if (sus < 0)
		sus = 0;
	if (s == 0)
		decay *= SAK_LIN_TO_DB;
	else if (sus > 0)
		decay = decay * 1000.0 / sus;
	SF2InstGen(sf, SF2_GEN_ATTACK_VOL, TimeCents(attack));
	SF2InstGen(sf, SF2_GEN_DECAY_VOL, TimeCents(decay));
	SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, sus);
	SF2InstGen(sf, SF2_GEN_RELEASE_VOL, TimeCents(release > 0 ? release * SAK_LIN_TO_DB : 0.005));
}

/*One zone: instrument record rec for MIDI keys lo-hi, sounding coarse semitones away; pan 0-127 or -1*/
static void AddZone(SF2File* sf, unsigned long rec, int lo, int hi, int coarse, int pan)
{
	int type = InstType(rec), idx = (int)(U16(rec) >> 3), looped = 1, root = 60, smp, fixed = 0;

	if (type == 5 || type == 6)
	{
		unsigned long h = SampleHeader(idx);
		if (!HeaderOk(h))
			return;
		fixed = type == 6;
		smp = PcmSample(sf, h, fixed, &looped);
		root = (signed char)U8(h + 0xD);
	}
	else if (type == 1 || type == 2)
	{
		smp = SquareSample(sf, idx & 3);
		root = 69;
	}
	else if (type == 3)
	{
		smp = WaveSample(sf, idx & 1);
		root = 69;
	}
	else if (type == 4)
	{
		int k;
		/*one zone a key: noise register = table[key - 15] (raw key = MIDI - 33)*/
		for (k = lo; k <= hi; k++)
		{
			int n = k + coarse - 48;
			n = n < 0 ? 0 : n > 35 ? 35 : n;
			smp = NoiseSample(sf, n, idx & 1);
			if (smp < 0)
				continue;
			SF2NewInstZone(sf);
			SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, k, k);
			if (pan >= 0 && pan != 63)
				SF2InstGen(sf, SF2_GEN_PAN, (pan - 63) * 500 / 64);
			AddEnvelope(sf, (int)U8(rec + 2));
			SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, 1);
			SF2InstGen(sf, SF2_GEN_ROOT_KEY, k);
			SF2InstGen(sf, SF2_GEN_SAMPLE_ID, smp);
		}
		return;
	}
	else
		return;
	if (smp < 0)
		return;
	SF2NewInstZone(sf);
	SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);
	if (pan >= 0 && pan != 63)
		SF2InstGen(sf, SF2_GEN_PAN, (pan - 63) * 500 / 64);
	AddEnvelope(sf, (int)U8(rec + 2));
	if (coarse != 0)
		SF2InstGen(sf, SF2_GEN_COARSE_TUNE, coarse < -120 ? -120 : coarse > 120 ? 120 : coarse);
	if (fixed)
		SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 0);
	SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, looped ? 1 : 0);
	SF2InstGen(sf, SF2_GEN_ROOT_KEY, root < 0 ? 0 : root > 127 ? 127 : root);
	SF2InstGen(sf, SF2_GEN_SAMPLE_ID, smp);
}

static int WriteSoundFont(const char* outPath, int* numPresets)
{
	char sfName[512], sf2Path[1100], name[32];
	size_t len, i;
	SF2File* sf;
	int b, p, k, inst, ok;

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
	for (b = 0; b < SAK_BANKS; b++)
		for (p = 0; p < SAK_PROGS; p++)
		{
			unsigned long rec = InstRecord(b, p);
			int type = InstType(rec);
			if (type == 0)
				continue;
			snprintf(name, sizeof(name), "Inst %d:%d", b, p);
			inst = SF2NewInstrument(sf, name);
			if (type == 7)
			{
				/*drum map: each MIDI key (raw key + 33) through the kit*/
				for (k = 36; k <= 0x4B + 33; k++)
				{
					unsigned long out;
					int outKey, pan;
					if (Resolve(rec, k - 33, &out, &outKey, &pan))
						AddZone(sf, out, k, k, outKey + 33 - k, pan);
				}
			}
			else
				AddZone(sf, rec, 0, 127, 0, -1);
			if (SF2InstZoneCount(sf, inst) == 0)
			{
				SF2DropInstrument(sf);
				continue;
			}
			SF2AddPreset(sf, name, p, b, inst);
			(*numPresets)++;
		}
	ok = SF2Write(sf, sf2Path);
	SF2Free(sf);
	if (ok)
		printf("SoundFont: %d preset(s) written to %s\n", *numPresets, sf2Path);
	return ok;
}

int SakuraProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	char samplePath[1100], sfxPath[1100];
	int i, songs = 0, sfx = 0, wavs = 0, presets = 0, err = 0, rateIdx;

	rom = ctx->romData;
	romLen = ctx->romSize;
	drvVers = SAKURA_VER_UKIUKI;
	songTab = ROMPtrToOfs(program->table);
	numSongs = (int)program->entries;
	instTab = ROMPtrToOfs(program->instruments);
	drumInstTab = ROMPtrToOfs(program->drumInsts);
	drumKitTab = ROMPtrToOfs(program->drumKits);
	envTab = ROMPtrToOfs(program->volEnvs);
	smpTab = ROMPtrToOfs(program->sampleBase);
	numSmps = (int)program->numSamples2;
	waveTab = ROMPtrToOfs(program->waves);
	noiseTab = ROMPtrToOfs(program->noiseTable);
	if (!Ok(songTab, 52UL * numSongs + 8) || !Ok(instTab, 512UL * SAK_BANKS) || !Ok(smpTab, 4UL * numSmps))
	{
		printf("ERROR: Sakura sound tables are outside the ROM!\n");
		return -1;
	}
	/*output mode after the song count: bits 0-2 = rate 1-5 (fixed-rate samples play at it)*/
	rateIdx = (int)(U8(songTab + 52UL * numSongs + 4) & 7);
	outRate = rates[rateIdx >= 1 && rateIdx <= 5 ? rateIdx - 1 : 2];
	SetEventMap();

	evs = NULL;
	numEvs = capEvs = 0;
	notes = (SakNote*)malloc(SAK_MAX_NOTES * sizeof(SakNote));
	if (notes == NULL)
		return -1;
	snprintf(sfxPath, sizeof(sfxPath), "%s/sfx", ctx->outPath);
	_mkdir(sfxPath);
	for (i = 0; i < numSongs; i++)
	{
		int r = ConvertSound(i, ctx->outPath);
		if (r > 0)
		{
			if (U8(songTab + 52UL * i) == 0)
				songs++;
			else
				sfx++;
		}
		else if (r < 0)
			err = 1;
	}
	free(evs);
	evs = NULL;
	free(notes);
	notes = NULL;

	snprintf(samplePath, sizeof(samplePath), "%s/samples", ctx->outPath);
	_mkdir(samplePath);
	for (i = 0; i < numSmps; i++)
	{
		unsigned long h = SampleHeader(i);
		int k, seen = 0;
		if (!HeaderOk(h))
			continue;
		for (k = 0; k < i && !seen; k++)
			seen = SampleHeader(k) == h;
		if (!seen)
			wavs += DumpSample(h, samplePath);
	}

	printf("Sakura: %d song(s), %d sound effect(s), %d sample(s)\n", songs, sfx, wavs);
	if (!WriteSoundFont(ctx->outPath, &presets))
		err = 1;
	return err ? -1 : (songs + sfx > 0);
}
