/*Nintendo (R&D2 - Super Mario Advance 2-4/A Link to the Past)

  Nintendo's in-house driver of Super Mario Advance 2, 3 and 4 and A Link to the Past & Four
  Swords (nsnd_technical_reference.md). Not MP2K: a byte-code sequencer with its own instrument
  banks, played by a 7-voice software mixer plus the four Game Boy channels.

  Everything is found from the sound configuration the game passes to the driver's init
  (the program's "table"): seven pointers to offset tables of sample banks, instrument banks,
  songs, sound-effect sets, the instrument-bank -> sample-bank map and the bank maps of the songs
  and of the sound-effect sets.

  Output, like the other engines: songN.mid for each song, the sound effects as sfx/setS_N.mid,
  the samples as WAV in samples/, and one SoundFont. MIDI bank = the driver's instrument bank
  (+64 for programs 128-255), program = the driver's program.

  MIDI: 24 ticks per quarter note, as in the driver; the tempo command is the BPM at 60 frames
  a second (x 59.7275/60 on hardware). Each track slot of a song is one channel (9 is skipped).
  Velocity, track volume (CC7) and song volume (CC11) are linear in the driver and go through the
  sqrt map, as for MP2K. Pitch bend (with the bend formula of each driver build), portamento
  (as pitch bend, range 24) and vibrato depth (CC1) are converted; the vibrato LFO of every
  zone is set to the driver's default speed.

  SoundFont: sampled instruments at their own rate, the PSG squares (duty), wave (the 16-byte
  wave) and noise (rendered per key from the driver's NR43 table), drum kits (key -> instrument
  with a fixed pan, played at the instrument's root), sample kits (key -> sample) and key splits.
  Envelopes are the driver's linear segment tables, matched by a SoundFont attack, hold, decay and
  sustain; the release is the driver's exponential (samples, wave) or hardware envelope fade.

  Not reproduced: the echo, the hard-panned PSG double volume, the nearest-neighbour resampling.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "NintSMA.h"
#include "SF2.h"

#define SMA_FRAME_HZ		59.7275
#define SMA_MAX_IBANKS		16
#define SMA_MAX_TRACKS		24
#define SMA_SLOTS			10
#define SMA_BEND_RANGE		24
#define SMA_PSG_AMP			15900		/*a full PSG note (volume 15, PSG at 50 %) against a full-velocity centred sample voice*/
#define SMA_NOISE_RATE		32768
#define SMA_NOISE_LEN		16384
#define SMA_MAX_SAMPLES		4096
#define SMA_MAX_TICKS		(24UL * 4 * 1000)
#define SMA_GEN_DELAY_VIB	23
#define SMA_GEN_FREQ_VIB	24

static unsigned char* rom;
static unsigned long romLen;
static int version;				/*NINTSMA_VER_SMA2 (build A: 1-byte tempo, no song volume) or NINTSMA_VER_SMA4*/

static unsigned long cfg[7];	/*file offsets of the configuration's tables*/
static int numIBanks, numSBanks;
static unsigned long iBank[SMA_MAX_IBANKS];	/*instrument bank -> file offset*/
static int iBankProgs[SMA_MAX_IBANKS];
static int iToS[SMA_MAX_IBANKS];			/*instrument bank -> sample bank*/
static unsigned char keyUsed[SMA_MAX_IBANKS][256][16];

/*The driver's NR43 values for noise notes (the same in every build)*/
static const unsigned char noiseTable[64] =
{
	0xD4, 0xC7, 0xC6, 0xC5, 0xC4, 0xB7, 0xB6, 0xB5, 0xB4, 0xA7, 0xA6, 0xA5, 0xA4, 0x97, 0x96, 0x95,
	0x94, 0x87, 0x86, 0x85, 0x84, 0x77, 0x76, 0x75, 0x74, 0x67, 0x66, 0x65, 0x64, 0x57, 0x56, 0x55,
	0x54, 0x47, 0x46, 0x45, 0x44, 0x37, 0x36, 0x35, 0x34, 0x27, 0x26, 0x25, 0x24, 0x17, 0x16, 0x15,
	0x14, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

static int Ok(unsigned long ofs, unsigned long n)
{
	return ofs < romLen && n <= romLen - ofs;
}

static unsigned int U8(unsigned long ofs)
{
	return ofs < romLen ? rom[ofs] : 0;
}

static unsigned int U16(unsigned long ofs)
{
	return Ok(ofs, 2) ? ReadLE16(&rom[ofs]) : 0;
}

static unsigned long U32(unsigned long ofs)
{
	return Ok(ofs, 4) ? ReadLE32(&rom[ofs]) : 0;
}

/*u32 offset table (entries relative to the table, count = first entry / 4)*/
static int OTableCount(unsigned long t)
{
	unsigned long n;
	if (!Ok(t, 4))
		return 0;
	n = U32(t);
	if (n % 4 != 0 || n / 4 > 1024 || !Ok(t, n))
		return 0;
	return (int)(n / 4);
}

static unsigned long OTableEntry(unsigned long t, int i)
{
	return t + U32(t + i * 4);
}

static int MidiLevel(int v)
{
	int r;
	if (v <= 0)
		return 0;
	if (v > 127)
		v = 127;
	r = (int)(sqrt(v / 127.0) * 127.0 + 0.5);
	return r > 127 ? 127 : r;
}

/*----------------------------------------------------------------------------------------------
  Instruments*/
typedef struct
{
	unsigned long ofs;			/*file offset of the record*/
	int type, flags, data, env, release, root, sweep;
} SmaInst;

static int ReadInst(int ib, unsigned int off, SmaInst* in)
{
	unsigned long a = iBank[ib] + off;
	if (off == 0 || (off & 1) || !Ok(a, 8))
		return 0;
	in->ofs = a;
	in->type = rom[a];
	in->flags = rom[a + 1];
	in->data = ReadLE16(&rom[a + 2]);
	in->env = ReadLE16(&rom[a + 4]);
	in->release = rom[a + 6];
	in->root = rom[a + 7];
	in->sweep = U8(a + 8);
	return 1;
}

static int ProgramRecord(int ib, int prog, SmaInst* in)
{
	if (ib < 0 || ib >= numIBanks || prog < 0 || prog >= iBankProgs[ib])
		return 0;
	return ReadInst(ib, U16(iBank[ib] + prog * 2), in);
}

/*Program table length: it ends where the lowest offset it or its records refer to begins*/
static int CountPrograms(int ib)
{
	unsigned long lo = 0x100000;
	int i;
	for (i = 0; (unsigned long)(2 * i) < lo && i < 256; i++)
	{
		unsigned int v = U16(iBank[ib] + i * 2);
		SmaInst in;
		if (v == 0 || (v & 1))
			continue;
		if (v < lo)
			lo = v;
		if (!ReadInst(ib, v, &in))
			continue;
		if ((in.type & 0xF0) == 0)
		{
			if (in.env != 0 && (unsigned long)in.env < lo)
				lo = in.env;
			if ((in.type == 3 || ((in.flags & 1) && in.type != 0)) && in.data != 0 && (unsigned long)in.data < lo)
				lo = in.data;
		}
		else if ((in.type == 0x10 || in.type == 0x11 || in.type == 0x12) && in.data != 0 && (unsigned long)in.data < lo)
			lo = in.data;
	}
	return i;
}

/*Sample header (16 bytes: length, rate, loop start, loop end) of sample `num` for instrument bank ib*/
static unsigned long SampleHeader(int ib, int num)
{
	unsigned long sb, h;
	if (iToS[ib] < 0 || iToS[ib] >= numSBanks)
		return 0;
	sb = OTableEntry(cfg[0], iToS[ib]);
	if (num < 0 || num >= OTableCount(sb))
		return 0;
	h = OTableEntry(sb, num);
	if (!Ok(h, 16) || U32(h + 4) < 1000 || U32(h + 4) > 100000)
		return 0;
	return h;
}

/*Stored PCM points of a sample: looped samples stop shortly after their loop end*/
static unsigned long SampleLength(unsigned long h)
{
	unsigned long len = U32(h + 12) != 0 ? U32(h + 12) : U32(h);
	if (len > romLen - (h + 16))
		len = romLen - (h + 16);
	return len;
}

/*----------------------------------------------------------------------------------------------
  MIDI events*/
typedef struct
{
	unsigned long time;
	int trk, order;
	unsigned long seq;
	int len;
	unsigned char d[8];
} SmaEv;

static SmaEv* evs;
static unsigned long numEvs, capEvs, evSeq;

static long AddEv(int trk, unsigned long time, int order, const unsigned char* d, int len)
{
	if (numEvs >= capEvs)
	{
		unsigned long cap = capEvs ? capEvs * 2 : 16384;
		SmaEv* bigger = (SmaEv*)realloc(evs, cap * sizeof(SmaEv));
		if (bigger == NULL)
			return -1;
		evs = bigger;
		capEvs = cap;
	}
	evs[numEvs].time = time;
	evs[numEvs].trk = trk;
	evs[numEvs].order = order;
	evs[numEvs].seq = evSeq++;
	evs[numEvs].len = len;
	memcpy(evs[numEvs].d, d, len);
	return (long)numEvs++;
}

static void AddCtrl(int trk, int chan, unsigned long time, int ctrl, int value)
{
	unsigned char e[3];
	e[0] = (unsigned char)(0xB0 | chan);
	e[1] = (unsigned char)ctrl;
	e[2] = (unsigned char)(value < 0 ? 0 : value > 127 ? 127 : value);
	AddEv(trk, time, 1, e, 3);
}

static void AddBend(int trk, int chan, unsigned long time, double semis)
{
	unsigned char e[3];
	int v = (int)floor(8192.0 + semis * 8192.0 / SMA_BEND_RANGE + 0.5);
	v = v < 0 ? 0 : v > 16383 ? 16383 : v;
	e[0] = (unsigned char)(0xE0 | chan);
	e[1] = (unsigned char)(v & 0x7F);
	e[2] = (unsigned char)(v >> 7);
	AddEv(trk, time, 1, e, 3);
}

static int CompareEvs(const void* a, const void* b)
{
	const SmaEv* x = (const SmaEv*)a;
	const SmaEv* y = (const SmaEv*)b;
	if (x->trk != y->trk)
		return x->trk < y->trk ? -1 : 1;
	if (x->time != y->time)
		return x->time < y->time ? -1 : 1;
	if (x->order != y->order)
		return x->order < y->order ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/*----------------------------------------------------------------------------------------------
  Sequencer*/
typedef struct
{
	int active, slot, chan;
	unsigned long ptr, time;
	unsigned long stack[8];
	int sp;
	int bank, ib, prog, noteLen, vel, restLen, adv, transpose;
	int volume, pan, bend, bendRange, lfoDepth;
	int portaOn, portaMode, portaKey, portaLen, portaDelay;
	int hold, heldKey;
	long heldOff;					/*note-off event of the held note, -1 if none*/
	double portaNow;				/*pitch offset (semitones) the last portamento left the channel at*/
	unsigned long* visited;		/*stack stamp of each address run (for the loop)*/
} SmaTrack;

static SmaTrack trk[SMA_SLOTS];
static long offEv[SMA_SLOTS][128];	/*pending note-off event of each key, -1 if none*/
static unsigned long seqBase, seqMap, seqStart, seqEnd;
static int tempo, songVol, isSfx;
static unsigned char slotUsed[SMA_SLOTS];
static unsigned long stopTime;		/*0: first pass (find the loops); else where every track stops*/
static unsigned long loopTime;		/*first pass: the latest time a track reached its loop*/

static void StartEvents(void);

static int SlotChannel(int slot)
{
	return slot < 9 ? slot : slot + 1;
}

static int ReadVarLen(SmaTrack* t)
{
	int b = (int)U8(t->ptr++);
	if (b & 0x80)
		b = ((b & 0x7F) << 8) | (int)U8(t->ptr++);
	return b;
}

/*Pitch bend of the track in semitones, by the bend formula of the driver build*/
static double BendSemis(const SmaTrack* t)
{
	double f, r = pow(2.0, t->bendRange / 12.0);
	if (t->bend == 0)
		return 0.0;
	if (version == NINTSMA_VER_SMA2)
		f = 1.0 + t->bend * (r - 1.0) / 128.0;
	else
	{
		f = 1.0 + abs(t->bend) * r / 128.0;
		if (t->bend < 0)
			f = 1.0 / f;
	}
	if (f <= 0.01)
		return -SMA_BEND_RANGE;
	return 12.0 * log(f) / log(2.0);
}

static void SetInstBank(SmaTrack* t)
{
	t->ib = (int)U16(seqMap + t->bank * 2);
	if (t->ib >= numIBanks)
		t->ib = 0;
}

static void EmitProgram(SmaTrack* t, unsigned long time)
{
	unsigned char e[2];
	AddCtrl(t->slot + 1, t->chan, time, 0, (t->ib & 63) + (t->prog >= 128 ? 64 : 0));
	AddCtrl(t->slot + 1, t->chan, time, 32, 0);
	e[0] = (unsigned char)(0xC0 | t->chan);
	e[1] = (unsigned char)(t->prog & 0x7F);
	AddEv(t->slot + 1, time, 1, e, 2);
}

/*Cut the notes still sounding on a slot at `time` (the driver releases them)*/
static void CutSlot(int slot, unsigned long time)
{
	int k;
	for (k = 0; k < 128; k++)
	{
		if (offEv[slot][k] >= 0 && evs[offEv[slot][k]].time > time)
			evs[offEv[slot][k]].time = time;
		offEv[slot][k] = -1;
	}
	trk[slot].heldOff = -1;
}

static void TrackReset(SmaTrack* t, int slot, unsigned long ptr, unsigned long time)
{
	unsigned long* visited = t->visited;
	memset(t, 0, sizeof(*t));
	t->visited = visited;
	if (t->visited != NULL)
		memset(t->visited, 0, (seqEnd - seqStart) * sizeof(unsigned long));
	t->active = 1;
	t->slot = slot;
	t->chan = SlotChannel(slot);
	t->ptr = ptr;
	t->time = time;
	t->bank = 0;
	SetInstBank(t);
	t->pan = 64;
	t->volume = 128;
	t->bendRange = 2;
	t->noteLen = 127;
	t->vel = 127;
	t->adv = isSfx;
	t->heldOff = -1;
}

/*Controllers at the start of a track (or what a spawned track inherits)*/
static void EmitTrackState(SmaTrack* t)
{
	int trkNo = t->slot + 1;
	slotUsed[t->slot] = 1;
	EmitProgram(t, t->time);
	AddCtrl(trkNo, t->chan, t->time, 101, 0);
	AddCtrl(trkNo, t->chan, t->time, 100, 0);
	AddCtrl(trkNo, t->chan, t->time, 6, SMA_BEND_RANGE);
	AddCtrl(trkNo, t->chan, t->time, 38, 0);
	AddCtrl(trkNo, t->chan, t->time, 7, MidiLevel(t->volume / 2));
	AddCtrl(trkNo, t->chan, t->time, 10, t->pan);
	AddCtrl(trkNo, t->chan, t->time, 11, MidiLevel(songVol / 2));
	AddCtrl(trkNo, t->chan, t->time, 1, 0);
	AddBend(trkNo, t->chan, t->time, BendSemis(t));
	t->portaNow = 0.0;
}

static void NoteOn(SmaTrack* t, int key, int vel, int lenTicks)
{
	int trkNo = t->slot + 1, k = (key + t->transpose) & 0xFF;
	unsigned long time = t->time, end;
	unsigned char e[3];
	double bend = BendSemis(t);
	long ev;

	if (vel == 0 || k > 127)
		return;
	/*a tied note takes over the voice of the note before it*/
	if (t->hold && t->heldOff >= 0)
	{
		if (evs[t->heldOff].time > time)
			evs[t->heldOff].time = time;
		offEv[t->slot][t->heldKey] = -1;
		t->heldOff = -1;
	}
	if (!t->hold && lenTicks <= 0)
		return;		/*the driver releases it at once, before it is heard*/
	if (t->ib < SMA_MAX_IBANKS)
		keyUsed[t->ib][t->prog][k >> 3] |= (unsigned char)(1 << (k & 7));

	/*portamento: slide between the note and a second key over part of the note*/
	if (t->portaOn)
	{
		double span = (double)(t->portaKey - k), startOfs, endOfs;
		unsigned long delay = (unsigned long)(t->portaDelay * (tempo > 0 ? tempo : 150) / 150);
		unsigned long dur = (unsigned long)((long)t->portaLen * (lenTicks > 0 ? lenTicks : 24) / 256);
		int steps, i;
		if (t->portaMode & 2)
		{
			startOfs = 0.0;
			endOfs = span;
		}
		else
		{
			startOfs = span;
			endOfs = 0.0;
		}
		AddBend(trkNo, t->chan, time, bend + startOfs);
		steps = dur > 24 ? 24 : (int)dur;
		for (i = 1; i <= steps; i++)
			AddBend(trkNo, t->chan, time + delay + dur * i / steps, bend + startOfs + (endOfs - startOfs) * i / steps);
		if (steps == 0)
			AddBend(trkNo, t->chan, time + delay, bend + endOfs);
		t->portaNow = endOfs;
		if (t->portaMode & 4)
			t->portaKey = k;
		else
			t->portaOn = 0;
	}
	else if (t->portaNow != 0.0)
	{
		AddBend(trkNo, t->chan, time, bend);
		t->portaNow = 0.0;
	}

	/*the same key still sounding ends here*/
	if (offEv[t->slot][k] >= 0 && evs[offEv[t->slot][k]].time > time)
		evs[offEv[t->slot][k]].time = time;
	e[0] = (unsigned char)(0x90 | t->chan);
	e[1] = (unsigned char)k;
	e[2] = (unsigned char)MidiLevel(vel > 127 ? 127 : vel);
	if (e[2] == 0)
		e[2] = 1;
	AddEv(trkNo, time, 2, e, 3);
	end = t->hold ? time + SMA_MAX_TICKS : time + (unsigned long)lenTicks;
	e[0] = (unsigned char)(0x80 | t->chan);
	e[2] = 0;
	ev = AddEv(trkNo, end, 0, e, 3);
	offEv[t->slot][k] = ev;
	if (t->hold)
	{
		t->heldOff = ev;
		t->heldKey = k;
	}
}

/*Release the notes of a tie (C5/C6 release every voice of the track)*/
static void ReleaseHeld(SmaTrack* t)
{
	if (t->heldOff >= 0)
	{
		if (evs[t->heldOff].time > t->time)
			evs[t->heldOff].time = t->time;
		offEv[t->slot][t->heldKey] = -1;
		t->heldOff = -1;
	}
}

/*Run one track until it waits; returns 0 while it runs on, 1 when it has ended*/
static int TrackStep(SmaTrack* t, int* spawnSlot, unsigned long* spawnPtr)
{
	int guard;
	*spawnSlot = -1;
	for (guard = 0; guard < 100000; guard++)
	{
		int c, a;
		unsigned long at = t->ptr;
		if (!Ok(t->ptr, 1) || t->time > SMA_MAX_TICKS)
			return 1;
		if (stopTime != 0 && t->time >= stopTime)
			return 3;
		if (stopTime == 0 && at >= seqStart && at < seqEnd && t->visited != NULL)
		{
			/*back where the track has been with the same calls: the loop*/
			unsigned long stamp = 1;
			int i;
			for (i = 0; i < t->sp; i++)
				stamp = stamp * 0x9E3779B1UL + t->stack[i];
			stamp |= 1;
			if (t->visited[at - seqStart] == stamp)
				return 2;
			t->visited[at - seqStart] = stamp;
		}
		c = (int)U8(t->ptr++);
		if ((unsigned int)c >= NINTSMA_NOTE_MIN && (unsigned int)c <= NINTSMA_NOTE_MAX)
		{
			int len = t->noteLen, vel = t->vel, frames;
			if ((unsigned int)c >= NINTSMA_NOTE_LEN_MIN && (unsigned int)c <= NINTSMA_NOTE_LEN_MAX)
			{
				len = t->noteLen = ReadVarLen(t) & 0xFFFF;
				vel = t->vel = (int)U8(t->ptr++);
				c -= (int)NINTSMA_NOTE_LEN_MIN;
			}
			frames = len;
			if (version == NINTSMA_VER_SMA2)
				frames = (int)(((unsigned long)len * 150 & 0xFFFF) / 150);	/*16-bit length: long notes wrap*/
			NoteOn(t, c, vel, frames);
			if (t->adv)
			{
				t->time += len;
				return 0;
			}
			continue;
		}
		switch (EventMap[c])
		{
		case NINTSMA_EVENT_REST:
			t->time += t->restLen;
			return 0;
		case NINTSMA_EVENT_REST_LEN:
			t->restLen = ReadVarLen(t) & 0xFFFF;
			t->time += t->restLen;
			return 0;
		case NINTSMA_EVENT_PROGRAM:
			t->prog = (int)U8(t->ptr++);
			EmitProgram(t, t->time);
			break;
		case NINTSMA_EVENT_PAN1:
			t->pan = (int)U8(t->ptr++);
			AddCtrl(t->slot + 1, t->chan, t->time, 10, t->pan);
			break;
		case NINTSMA_EVENT_PRIORITY:
			t->ptr++;
			break;
		case NINTSMA_EVENT_TIE_ON:
		case NINTSMA_EVENT_TIE_OFF:
			ReleaseHeld(t);
			t->hold = EventMap[c] == NINTSMA_EVENT_TIE_ON;
			break;
		case NINTSMA_EVENT_BANK:
			t->bank = (int)U8(t->ptr++);
			t->prog = 0;
			SetInstBank(t);
			EmitProgram(t, t->time);
			break;
		case NINTSMA_EVENT_ADV_TIME_ON:
			t->adv = 1;
			break;
		case NINTSMA_EVENT_ADV_TIME_OFF:
			t->adv = 0;
			break;
		case NINTSMA_EVENT_CALL_HOOK:
			t->ptr++;
			break;
		case NINTSMA_EVENT_VOL:
			t->volume = (int)U8(t->ptr++);
			AddCtrl(t->slot + 1, t->chan, t->time, 7, MidiLevel(t->volume / 2));
			break;
		case NINTSMA_EVENT_BEND:
		case NINTSMA_EVENT_BEND_RANGE:
			a = (int)U8(t->ptr++);
			if (EventMap[c] == NINTSMA_EVENT_BEND)
				t->bend = (signed char)a;
			else
				t->bendRange = a;
			AddBend(t->slot + 1, t->chan, t->time, BendSemis(t) + t->portaNow);
			break;
		case NINTSMA_EVENT_ECHO:
		case NINTSMA_EVENT_VIBRATO_DELAY:
		case NINTSMA_EVENT_VIBRATO_SPEED:
			t->ptr++;
			break;
		case NINTSMA_EVENT_TEMPO:
			tempo = version == NINTSMA_VER_SMA2 ? (int)U8(t->ptr++) : ReadVarLen(t);
			if (tempo > 0)
			{
				unsigned char e[6];
				unsigned long us = (unsigned long)(3.6e9 / (tempo * SMA_FRAME_HZ) + 0.5);
				e[0] = 0xFF;
				e[1] = 0x51;
				e[2] = 3;
				e[3] = (unsigned char)(us >> 16);
				e[4] = (unsigned char)(us >> 8);
				e[5] = (unsigned char)us;
				AddEv(0, t->time, 1, e, 6);
			}
			break;
		case NINTSMA_EVENT_VIBRATO_DEPTH:
			t->lfoDepth = (int)U8(t->ptr++);
			a = t->lfoDepth * 1065 / 1000;
			AddCtrl(t->slot + 1, t->chan, t->time, 1, a > 127 ? 127 : a);
			break;
		case NINTSMA_EVENT_PORTAMENTO_OFF:
			t->portaOn = 0;
			break;
		case NINTSMA_EVENT_TRANSPOSE:
			t->transpose = (signed char)U8(t->ptr++);
			break;
		case NINTSMA_EVENT_GLOBAL_VOL:
		{
			int s;
			songVol = (int)U8(t->ptr++);
			for (s = 0; s < SMA_SLOTS; s++)
				if (trk[s].active)
					AddCtrl(s + 1, trk[s].chan, t->time, 11, MidiLevel(songVol / 2));
			break;
		}
		case NINTSMA_EVENT_JUMP:
			t->ptr = seqBase + U16(t->ptr);
			break;
		case NINTSMA_EVENT_CALL:
			if (t->sp < 8)
				t->stack[t->sp++] = t->ptr + 2;
			t->ptr = seqBase + U16(t->ptr);
			break;
		case NINTSMA_EVENT_SLOT:
			*spawnSlot = (int)U8(t->ptr);
			*spawnPtr = seqBase + U16(t->ptr + 1);
			t->ptr += 3;
			return 0;
		case NINTSMA_EVENT_RETURN:
			if (t->sp == 0)
				return 1;
			t->ptr = t->stack[--t->sp];
			break;
		case NINTSMA_EVENT_PORTAMENTO:
			t->portaMode = c & 15;
			t->portaKey = (int)((U8(t->ptr) + t->transpose) & 0xFF);
			t->portaLen = (int)U8(t->ptr + 1);
			t->portaDelay = (c & 1) ? (int)U8(t->ptr + 2) : 0;
			t->ptr += (c & 1) ? 3 : 2;
			t->portaOn = 1;
			break;
		default:
			break;		/*NINTSMA_EVENT_NOP: one-byte no-ops*/
		}
	}
	return 1;
}

/*Notes and the command bytes of each driver build*/
static void SetEventMap(void)
{
	int c;
	memset(EventMap, 0, sizeof(EventMap));
	NINTSMA_NOTE_MIN = 0x00;		/*00-5F: note with the last length and velocity*/
	NINTSMA_NOTE_MAX = 0xBF;
	NINTSMA_NOTE_LEN_MIN = 0x60;	/*60-BF: note with its own length and velocity*/
	NINTSMA_NOTE_LEN_MAX = 0xBF;
	for (c = 0xC0; c < 0x100; c++)
		EventMap[c] = NINTSMA_EVENT_NOP;		/*others: one-byte no-ops*/
	EventMap[0xC0] = NINTSMA_EVENT_REST;
	EventMap[0xC1] = NINTSMA_EVENT_REST_LEN;
	EventMap[0xC2] = NINTSMA_EVENT_PROGRAM;
	EventMap[0xC3] = NINTSMA_EVENT_PAN1;
	EventMap[0xC4] = NINTSMA_EVENT_PRIORITY;
	EventMap[0xC5] = NINTSMA_EVENT_TIE_ON;
	EventMap[0xC6] = NINTSMA_EVENT_TIE_OFF;
	EventMap[0xC7] = NINTSMA_EVENT_BANK;
	EventMap[0xC8] = NINTSMA_EVENT_ADV_TIME_ON;
	EventMap[0xC9] = NINTSMA_EVENT_ADV_TIME_OFF;
	EventMap[0xCA] = NINTSMA_EVENT_CALL_HOOK;
	for (c = 0xD0; c <= 0xDF; c++)
		EventMap[c] = NINTSMA_EVENT_PORTAMENTO;
	EventMap[0xE0] = NINTSMA_EVENT_VOL;
	EventMap[0xE1] = NINTSMA_EVENT_BEND;
	EventMap[0xE2] = NINTSMA_EVENT_BEND_RANGE;
	EventMap[0xE3] = NINTSMA_EVENT_ECHO;
	EventMap[0xE4] = NINTSMA_EVENT_TEMPO;
	EventMap[0xE5] = NINTSMA_EVENT_VIBRATO_DELAY;
	EventMap[0xE6] = NINTSMA_EVENT_VIBRATO_SPEED;
	EventMap[0xE7] = NINTSMA_EVENT_VIBRATO_DEPTH;
	EventMap[0xE8] = NINTSMA_EVENT_PORTAMENTO_OFF;
	EventMap[0xE9] = NINTSMA_EVENT_TRANSPOSE;
	if (version != NINTSMA_VER_SMA2)
		EventMap[0xEA] = NINTSMA_EVENT_GLOBAL_VOL;		/*song volume: not in the SMA2 build*/
	EventMap[0xF0] = NINTSMA_EVENT_JUMP;
	EventMap[0xF4] = NINTSMA_EVENT_CALL;
	EventMap[0xF8] = NINTSMA_EVENT_SLOT;
	EventMap[0xFF] = NINTSMA_EVENT_RETURN;
}

/*Run a song or a sound effect: tracks[slot] start addresses (0 = none)*/
static void RunSequence(const unsigned long* starts)
{
	int s;
	unsigned long* visited[SMA_SLOTS];

	memset(slotUsed, 0, sizeof(slotUsed));
	for (s = 0; s < SMA_SLOTS; s++)
	{
		int k;
		visited[s] = (unsigned long*)calloc(seqEnd - seqStart, sizeof(unsigned long));
		memset(&trk[s], 0, sizeof(trk[s]));
		trk[s].visited = visited[s];
		for (k = 0; k < 128; k++)
			offEv[s][k] = -1;
	}
	for (s = 0; s < SMA_SLOTS; s++)
	{
		if (starts[s] == 0)
			continue;
		TrackReset(&trk[s], s, starts[s], 0);
		EmitTrackState(&trk[s]);
	}

	/*Frame order: the track with the earliest time runs; ties in slot order*/
	for (;;)
	{
		int best = -1, r, spawnSlot;
		unsigned long spawnPtr = 0;
		for (s = 0; s < SMA_SLOTS; s++)
			if (trk[s].active && (best < 0 || trk[s].time < trk[best].time))
				best = s;
		if (best < 0)
			break;
		r = TrackStep(&trk[best], &spawnSlot, &spawnPtr);
		if (r != 0)
		{
			trk[best].active = 0;
			if (r == 1)
				CutSlot(best, trk[best].time);		/*a track that ends releases its notes*/
			else if (r == 3)
				CutSlot(best, stopTime);			/*the end of the song's first loop*/
			else
			{
				ReleaseHeld(&trk[best]);			/*the loop: a tied note ends there*/
				if (trk[best].time > loopTime)
					loopTime = trk[best].time;
			}
			continue;
		}
		if (spawnSlot >= 0 && spawnSlot < SMA_SLOTS)
		{
			/*F8: a new track in that slot, inheriting this track's settings*/
			SmaTrack* p = &trk[best];
			SmaTrack* n = &trk[spawnSlot];
			unsigned long time = p->time;
			SmaTrack copy = *p;
			if (n->active || spawnSlot == best)
				CutSlot(spawnSlot, time);
			TrackReset(n, spawnSlot, spawnPtr, time);
			n->bank = copy.bank;
			n->ib = copy.ib;
			n->prog = copy.prog;
			n->pan = copy.pan;
			n->volume = copy.volume;
			n->bend = copy.bend;
			n->bendRange = copy.bendRange;
			n->transpose = copy.transpose;
			EmitTrackState(n);
			if (spawnSlot == best)
				continue;
		}
	}
	for (s = 0; s < SMA_SLOTS; s++)
	{
		free(visited[s]);
		trk[s].visited = NULL;
	}
}

/*Tracks loop at different lengths: the first pass finds where the last one reaches its loop;
  the second runs every track up to there (shorter loops repeat) and stops*/
static void RunLoops(const unsigned long* starts)
{
	stopTime = 0;
	loopTime = 0;
	StartEvents();
	RunSequence(starts);
	if (loopTime == 0)
		return;
	stopTime = loopTime;
	StartEvents();
	RunSequence(starts);
	stopTime = 0;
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

static int WriteMidi(const char* fileName)
{
	unsigned char hdr[14] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 0, 0, 24 };
	unsigned long i = 0;
	int t, numTrk = 0, ok = 1;
	FILE* f;

	for (t = 0; t < SMA_SLOTS; t++)
		numTrk += slotUsed[t];
	if (numTrk == 0)
		return 0;
	qsort(evs, numEvs, sizeof(SmaEv), CompareEvs);
	if ((f = OpenOutFile(fileName)) == NULL)
		return -1;
	hdr[11] = (unsigned char)(numTrk + 1);
	ok &= fwrite(hdr, 1, 14, f) == 14;
	for (t = 0; t <= SMA_SLOTS && ok; t++)
	{
		long lenPos, endPos;
		unsigned long last = 0;
		if (t > 0 && !slotUsed[t - 1])
		{
			while (i < numEvs && evs[i].trk == t)
				i++;
			continue;
		}
		ok &= fwrite("MTrk\0\0\0\0", 1, 8, f) == 8;
		lenPos = ftell(f);
		while (i < numEvs && evs[i].trk < t)
			i++;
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

/*Start a sequence: the conductor's first tempo*/
static void StartEvents(void)
{
	unsigned char e[6];
	unsigned long us = (unsigned long)(3.6e9 / (150 * SMA_FRAME_HZ) + 0.5);
	numEvs = 0;
	evSeq = 0;
	tempo = 150;
	songVol = 128;
	e[0] = 0xFF;
	e[1] = 0x51;
	e[2] = 3;
	e[3] = (unsigned char)(us >> 16);
	e[4] = (unsigned char)(us >> 8);
	e[5] = (unsigned char)us;
	AddEv(0, 0, 0, e, 6);
}

static int ConvertSong(int num, const char* outPath)
{
	unsigned long song = OTableEntry(cfg[2], num), starts[SMA_SLOTS];
	int count, i, next;
	char fileName[1100];

	if (!Ok(song, 2))
		return 0;
	count = (signed char)U8(song);
	if (count <= 0)
		return 0;
	memset(starts, 0, sizeof(starts));
	for (i = 0; i < count && i < SMA_SLOTS; i++)
	{
		unsigned int o = U16(song + 2 + i * 2);
		if (o != 0)
			starts[i] = song + o;
	}
	seqBase = song;
	seqMap = num < OTableCount(cfg[5]) ? OTableEntry(cfg[5], num) : 0;
	/*the song's code runs to the next song (or 64 KiB: offsets are 16-bit)*/
	seqStart = song;
	seqEnd = song + 0x10000 < romLen ? song + 0x10000 : romLen;
	for (next = 0; next < OTableCount(cfg[2]); next++)
	{
		unsigned long o = OTableEntry(cfg[2], next);
		if (o > song && o < seqEnd)
			seqEnd = o;
	}
	isSfx = 0;
	RunLoops(starts);
	snprintf(fileName, sizeof(fileName), "%s/song%d.mid", outPath, num + 1);
	return WriteMidi(fileName);
}

static int ConvertSfx(int set, int idx, unsigned long setOfs, const char* sfxPath)
{
	unsigned long starts[SMA_SLOTS];
	char fileName[1100];

	memset(starts, 0, sizeof(starts));
	starts[0] = setOfs + U16(setOfs + idx * 2);
	seqBase = setOfs;
	seqMap = set < OTableCount(cfg[6]) ? OTableEntry(cfg[6], set) : 0;
	seqStart = setOfs;
	seqEnd = setOfs + 0x10000 < romLen ? setOfs + 0x10000 : romLen;
	isSfx = 1;
	RunLoops(starts);
	snprintf(fileName, sizeof(fileName), "%s/set%d_%03d.mid", sfxPath, set, idx);
	return WriteMidi(fileName);
}

/*Sounds in a sound-effect set: u16 offsets, the table ends where the lowest offset begins*/
static int SfxCount(unsigned long setOfs)
{
	unsigned long lo = 0x10000;
	int n = 0;
	while (n < 4096 && (unsigned long)(2 * n) < lo && Ok(setOfs + n * 2, 2))
	{
		unsigned int v = U16(setOfs + n * 2);
		if (v != 0 && v < lo)
			lo = v;
		n++;
	}
	return n;
}

/*----------------------------------------------------------------------------------------------
  Samples and the SoundFont*/
static unsigned long smpKey[SMA_MAX_SAMPLES];
static int smpIndex[SMA_MAX_SAMPLES], numSmp;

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
	if (numSmp < SMA_MAX_SAMPLES)
	{
		smpKey[numSmp] = key;
		smpIndex[numSmp] = idx;
		numSmp++;
	}
	return idx;
}

static int DumpSample(unsigned long h, const char* samplePath)
{
	unsigned long len = SampleLength(h), ls = U32(h + 8), le = U32(h + 12), i;
	unsigned char* data;
	char fileName[1100];
	int ok;

	if (len == 0)
		return 0;
	data = (unsigned char*)malloc(len);
	if (data == NULL)
		return 0;
	for (i = 0; i < len; i++)
		data[i] = rom[h + 16 + i] ^ 0x80;
	snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(h));
	ok = WriteWAV8(fileName, data, len, U32(h + 4), le != 0 && le <= len && ls < le, ls, le > 0 ? le - 1 : 0);
	free(data);
	return ok;
}

/*SoundFont sample of a sample header; *looped tells whether it loops*/
static int PcmSample(SF2File* sf, unsigned long h, int* looped)
{
	unsigned long len = SampleLength(h), ls = U32(h + 8), le = U32(h + 12), i, n;
	int16_t* data;
	char name[32];
	int idx;

	*looped = le != 0 && le <= len && ls < le;
	if ((idx = FindSmp(h)) != -2)
		return idx;
	if (len == 0)
		return -1;
	n = *looped ? le : len;
	data = (int16_t*)malloc((n + 8) * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (i = 0; i < n; i++)
		data[i] = (int16_t)((signed char)rom[h + 16 + i] * 256);
	/*points after the loop end repeat the loop start, for synthesizers that read past it*/
	for (i = 0; *looped && i < 8; i++)
		data[n + i] = data[ls + (i % (le - ls))];
	snprintf(name, sizeof(name), "Smp %08lX", OfsToPtr(h));
	idx = SF2AddSample(sf, name, data, *looped ? n + 8 : n, U32(h + 4), 60, 0, *looped ? ls : 0, *looped ? le : n);
	free(data);
	return KeepSmp(h, idx);
}

/*Square of a duty (0-3): 4 periods at A4*/
static int SquareSample(SF2File* sf, int duty)
{
	static const int high[4] = { 4, 8, 16, 24 };
	int16_t data[128];
	char name[32];
	int i, idx;
	if ((idx = FindSmp(0x20000000UL | (unsigned long)duty)) != -2)
		return idx;
	for (i = 0; i < 128; i++)
		data[i] = (int16_t)((i % 32) < high[duty & 3] ? SMA_PSG_AMP : -SMA_PSG_AMP);
	snprintf(name, sizeof(name), "Square %d", duty & 3);
	return KeepSmp(0x20000000UL | (unsigned long)duty, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

/*Wave channel: the 16-byte wave, 4 periods at A4*/
static int WaveSample(SF2File* sf, unsigned long wave)
{
	int16_t data[128];
	char name[32];
	int i, j, idx;
	if ((idx = FindSmp(0x80000000UL | wave)) != -2)
		return idx;
	for (i = 0; i < 4; i++)
		for (j = 0; j < 32; j++)
		{
			int n = Ok(wave, 16) ? (j & 1 ? rom[wave + j / 2] & 15 : rom[wave + j / 2] >> 4) : 8;
			data[i * 32 + j] = (int16_t)((2 * n - 15) * SMA_PSG_AMP / 15);
		}
	snprintf(name, sizeof(name), "Wave %08lX", OfsToPtr(wave));
	return KeepSmp(0x80000000UL | wave, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

/*Noise at index n of the driver's NR43 table, 15- or 7-bit, at SMA_NOISE_RATE, looped*/
static int NoiseSample(SF2File* sf, int n, int shortLfsr)
{
	unsigned long key = 0x40000000UL | ((unsigned long)shortLfsr << 8) | (unsigned long)n;
	int16_t* data;
	unsigned int lfsr = 0x7FFF;
	int nr43 = n < 64 ? noiseTable[n] : 0, r = nr43 & 7, s = nr43 >> 4, i, idx;
	double freq = 524288.0 / (r ? r : 0.5) / (double)(2UL << s), phase = 0.0;
	char name[32];

	if ((idx = FindSmp(key)) != -2)
		return idx;
	data = (int16_t*)malloc(SMA_NOISE_LEN * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (i = 0; i < SMA_NOISE_LEN; i++)
	{
		phase += freq / SMA_NOISE_RATE;
		while (phase >= 1.0)
		{
			int bit = (lfsr ^ (lfsr >> 1)) & 1;
			phase -= 1.0;
			lfsr = (lfsr >> 1) | (bit << 14);
			if (shortLfsr)
				lfsr = (lfsr & ~0x40u) | (bit << 6);
		}
		data[i] = (int16_t)((lfsr & 1) ? -SMA_PSG_AMP : SMA_PSG_AMP);
	}
	snprintf(name, sizeof(name), "Noise %02X%s", nr43, shortLfsr ? " 7" : "");
	idx = SF2AddSample(sf, name, data, SMA_NOISE_LEN, SMA_NOISE_RATE, 60, 0, 0, SMA_NOISE_LEN);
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

/*The envelope table {s16 frames, s16 level} as attack, hold, decay, sustain and level*/
typedef struct
{
	double attack, hold, decay;
	int sustain, atten;
} SmaEnv;

static void ReadEnvelope(unsigned long table, int flat, SmaEnv* env)
{
	double frames[32], levels[32], peak = 0.0, t = 0.0, final;
	int n = 0, i, top = -1;

	env->attack = env->hold = env->decay = 0.0;
	env->sustain = 0;
	env->atten = 0;
	if (flat)
		return;
	while (n < 32 && Ok(table + n * 4, 4) && (short)U16(table + n * 4) >= 0)
	{
		int f = (short)U16(table + n * 4);
		frames[n] = f > 0 ? f : 1;
		levels[n] = (short)U16(table + n * 4 + 2);
		if (levels[n] < 0)
			levels[n] = 0;
		n++;
	}
	if (n == 0)
	{
		env->sustain = 1440;		/*no segment: the level stays 0*/
		return;
	}
	for (i = 0; i < n; i++)
		if (levels[i] > peak)
		{
			peak = levels[i];
			top = i;
		}
	if (top < 0)
	{
		env->sustain = 1440;
		return;
	}
	/*attack: up to the first segment that reaches the peak (linear in both)*/
	for (i = 0; i <= top; i++)
		t += frames[i];
	env->attack = (frames[0] <= 1 && top == 0) ? 0.0 : t / SMA_FRAME_HZ;
	/*hold: segments that stay at the peak*/
	for (t = 0.0, i = top + 1; i < n && levels[i] == peak; i++)
		t += frames[i];
	env->hold = t / SMA_FRAME_HZ;
	/*decay: the rest, to the level the envelope holds at the end*/
	for (t = 0.0; i < n; i++)
		t += frames[i];
	final = levels[n - 1] / peak;
	env->atten = peak >= 32767.0 ? 0 : (int)floor(-200.0 * log10(peak / 32767.0) + 0.5);
	if (final >= 0.999)
		env->decay = 0.0;
	else
	{
		/*a linear fall to `final` matched where it ends (40 dB down if it falls to nothing)*/
		double target = final > 0.01 ? -20.0 * log10(final) : 40.0;
		env->decay = t / SMA_FRAME_HZ * 96.0 / target;
		env->sustain = final > 0.01 ? (int)floor(target * 10.0 + 0.5) : 1440;
	}
}

/*Release time of a record: samples and the wave fade by (release + 230) / 512 a frame;
  squares and noise get a hardware envelope of release >> 5 steps (1/64 s each)*/
static double ReleaseTime(int type, int release)
{
	if (type == 1 || type == 2 || type == 4)
	{
		int step = release >> 5;
		if (step == 0)
			return 0.0;
		return 15.0 * step / 64.0 * 0.99 * 96.0 / 40.0;
	}
	return 96.0 / (-20.0 * log10((release + 230) / 512.0)) / SMA_FRAME_HZ;
}

/*One zone over keys lo-hi for a plain record (types 0-4).
  kit: the driver plays it at key 48 relative to its root (drum kits); pan: fixed pan (-1 none).
  sampleNum >= 0: a sample-kit key (that sample, natural pitch, flat envelope).*/
static void AddZone(SF2File* sf, int ib, const SmaInst* in, int lo, int hi, int kit, int pan, int sampleNum, unsigned long top)
{
	SmaEnv env;
	int idx = -1, looped = 1, root = 60, coarse = 0, type = sampleNum >= 0 ? 0 : in->type;
	double rel;

	if (type == 0)
	{
		unsigned long h = SampleHeader(ib, sampleNum >= 0 ? sampleNum : in->data);
		if (h == 0)
			return;
		idx = PcmSample(sf, h, &looped);
		root = sampleNum >= 0 ? lo : kit ? lo : in->root;
		coarse = sampleNum >= 0 ? 0 : kit ? 48 - in->root : 0;
	}
	else if (type == 1 || type == 2)
	{
		int duty = in->data;
		if (in->flags & 1)
			duty = (int)U8(iBank[ib] + in->data + 2);
		idx = SquareSample(sf, duty & 3);
		root = kit ? lo : in->root + 9;
		coarse = kit ? 48 - in->root - 9 : 0;
	}
	else if (type == 3)
	{
		/*the driver takes the wave from the top record (a kit's own data for a wave in a kit)*/
		idx = WaveSample(sf, iBank[ib] + (top != 0 ? U16(top + 2) : (unsigned long)in->data));
		root = kit ? lo : in->root + 21;
		coarse = kit ? 48 - in->root - 21 : 0;
	}
	else if (type == 4)
	{
		int mode = in->data;
		int n = kit ? 96 - in->root : lo + 48 - in->root;
		if (in->flags & 1)
			mode = (int)U8(iBank[ib] + in->data + 2);
		n = n < 0 ? 0 : n > 119 ? 119 : n;
		idx = NoiseSample(sf, n, mode != 0);
		root = lo;
		hi = lo;
	}
	if (idx < 0)
		return;

	ReadEnvelope(iBank[ib] + in->env, sampleNum >= 0, &env);
	rel = ReleaseTime(type, sampleNum >= 0 ? 0 : in->release);

	SF2NewInstZone(sf);
	SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);
	if (pan >= 0 && pan != 64)
		SF2InstGen(sf, SF2_GEN_PAN, (pan - 64) * 500 / 64 < -500 ? -500 : (pan - 64) * 500 / 64 > 500 ? 500 : (pan - 64) * 500 / 64);
	SF2InstGen(sf, SMA_GEN_DELAY_VIB, -12000);
	SF2InstGen(sf, SMA_GEN_FREQ_VIB, -1250);		/*the driver's default LFO speed: about 4 Hz*/
	SF2InstGen(sf, SF2_GEN_ATTACK_VOL, TimeCents(env.attack));
	if (env.hold > 0.0)
		SF2InstGen(sf, SF2_GEN_HOLD_VOL, TimeCents(env.hold));
	SF2InstGen(sf, SF2_GEN_DECAY_VOL, TimeCents(env.decay));
	SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, env.sustain);
	SF2InstGen(sf, SF2_GEN_RELEASE_VOL, TimeCents(rel));
	if (env.atten > 0)
		SF2InstGen(sf, SF2_GEN_ATTENUATION, env.atten > 1440 ? 1440 : env.atten);
	if (coarse != 0)
		SF2InstGen(sf, SF2_GEN_COARSE_TUNE, coarse < -120 ? -120 : coarse > 120 ? 120 : coarse);
	SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, looped ? 1 : 0);
	SF2InstGen(sf, SF2_GEN_ROOT_KEY, root < 0 ? 0 : root > 127 ? 127 : root);
	SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
}

static int KeyIsUsed(int ib, int p, int k)
{
	return (keyUsed[ib][p][k >> 3] >> (k & 7)) & 1;
}

/*Zones of a plain record over lo-hi: noise gets a zone for each key played*/
static void AddPlain(SF2File* sf, int ib, int p, const SmaInst* in, int lo, int hi)
{
	int k;
	if ((in->type & 0xF0) != 0 || in->type > 4)
		return;
	if (in->type != 4)
	{
		AddZone(sf, ib, in, lo, hi, 0, -1, -1, 0);
		return;
	}
	for (k = lo; k <= hi; k++)
		if (KeyIsUsed(ib, p, k))
			AddZone(sf, ib, in, k, k, 0, -1, -1, 0);
}

static int AddPreset(SF2File* sf, int ib, int p)
{
	SmaInst top, sub;
	char name[32];
	int inst, k;

	if (!ProgramRecord(ib, p, &top))
		return 0;
	if ((top.type & 0xF0) == 0 && top.type > 4)
		return 0;
	if (top.type > 0x12 || (top.type >= 0x05 && top.type < 0x10))
		return 0;
	snprintf(name, sizeof(name), "Bank %d Prog %d", ib, p);
	inst = SF2NewInstrument(sf, name);
	if (inst < 0)
		return 0;

	if ((top.type & 0xF0) == 0)
		AddPlain(sf, ib, p, &top, 0, 127);
	else if (top.type == 0x10)
	{
		/*drum kit: key k plays entry (k - first key) {u16 instrument, u8 pan} at the
		  instrument's root, with that pan; only the keys the sequences play get a zone*/
		for (k = 0; k < 128; k++)
		{
			unsigned long e = iBank[ib] + top.data + 4 * ((k - (top.env & 0xFF)) & 0xFF);
			if (!KeyIsUsed(ib, p, k) || !Ok(e, 4) || !ReadInst(ib, U16(e), &sub) || sub.type > 4)
				continue;
			AddZone(sf, ib, &sub, k, k, 1, (int)U8(e + 2), -1, top.ofs);
		}
	}
	else if (top.type == 0x11)
	{
		/*sample kit: key k plays sample table[k] at its own rate*/
		for (k = 0; k < 128; k++)
			if (KeyIsUsed(ib, p, k))
				AddZone(sf, ib, &top, k, k, 1, -1, (int)U16(iBank[ib] + top.data + 2 * k), 0);
	}
	else if (top.type == 0x12)
	{
		/*key split: entries {u8 highest key, 0, u16 instrument}, ascending*/
		unsigned long e = iBank[ib] + top.data;
		int lo = 0, n;
		for (n = 0; n < 128 && lo <= 127 && Ok(e, 4); n++, e += 4)
		{
			int high = (int)U8(e);
			if (high < lo)
				continue;
			if (ReadInst(ib, U16(e + 2), &sub))
				AddPlain(sf, ib, p, &sub, lo, high > 127 ? 127 : high);
			lo = high + 1;
		}
	}
	if (SF2InstZoneCount(sf, inst) == 0)
	{
		SF2DropInstrument(sf);
		return 0;
	}
	SF2AddPreset(sf, name, p & 0x7F, (ib & 63) + (p >= 128 ? 64 : 0), inst);
	return 1;
}

static int WriteSoundFont(const char* outPath, int* numPresets)
{
	char sfName[512], sf2Path[1100];
	size_t len, i;
	SF2File* sf;
	int b, p, ok;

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

	sf = SF2New(sfName);
	if (sf == NULL)
		return 0;
	numSmp = 0;
	*numPresets = 0;
	for (b = 0; b < numIBanks; b++)
	{
		int dup = 0, b2;
		for (b2 = 0; b2 < b; b2++)
			dup |= iBank[b2] == iBank[b] && iToS[b2] == iToS[b];
		for (p = 0; p < iBankProgs[b]; p++)
		{
			if (dup)
			{
				/*the same bank twice: the keys either one plays*/
				int k;
				for (b2 = 0; b2 < b; b2++)
					if (iBank[b2] == iBank[b] && iToS[b2] == iToS[b])
						for (k = 0; k < 16; k++)
							keyUsed[b][p][k] |= keyUsed[b2][p][k];
			}
			*numPresets += AddPreset(sf, b, p);
		}
	}
	ok = SF2Write(sf, sf2Path);
	SF2Free(sf);
	if (ok)
		printf("SoundFont: %d preset(s) written to %s\n", *numPresets, sf2Path);
	return ok;
}

int NintSMAProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	unsigned long cfgOfs;
	char samplePath[1100], sfxPath[1100];
	int i, b, songs = 0, sfx = 0, wavs = 0, presets = 0, err = 0, numSongs, numSets;

	rom = ctx->romData;
	romLen = ctx->romSize;
	version = program->smaVersion == 1 ? NINTSMA_VER_SMA2 : NINTSMA_VER_SMA4;
	SetEventMap();
	cfgOfs = ROMPtrToOfs(program->table);
	if (!Ok(cfgOfs, 28))
	{
		printf("ERROR: SMA sound configuration is outside the ROM!\n");
		return -1;
	}
	for (i = 0; i < 7; i++)
	{
		unsigned long p = U32(cfgOfs + i * 4);
		cfg[i] = IsROMPtr(p) ? ROMPtrToOfs(p) : romLen;
	}
	numSBanks = OTableCount(cfg[0]);
	numIBanks = OTableCount(cfg[1]);
	numSongs = OTableCount(cfg[2]);
	numSets = OTableCount(cfg[3]);
	if (numIBanks == 0 || numSBanks == 0 || numIBanks > SMA_MAX_IBANKS)
	{
		printf("ERROR: SMA sound configuration at 0x%08lX is not valid!\n", (unsigned long)program->table);
		return -1;
	}
	for (b = 0; b < numIBanks; b++)
	{
		iBank[b] = OTableEntry(cfg[1], b);
		iToS[b] = (int)U16(cfg[4] + b * 2);
		iBankProgs[b] = CountPrograms(b);
	}
	memset(keyUsed, 0, sizeof(keyUsed));

	/*Songs and sound effects*/
	evs = NULL;
	numEvs = capEvs = 0;
	for (i = 0; i < numSongs; i++)
	{
		int r = ConvertSong(i, ctx->outPath);
		if (r > 0)
			songs++;
		else if (r < 0)
			err = 1;
	}
	snprintf(sfxPath, sizeof(sfxPath), "%s/sfx", ctx->outPath);
	if (numSets > 0)
		_mkdir(sfxPath);
	for (i = 0; i < numSets && !err; i++)
	{
		unsigned long setOfs = OTableEntry(cfg[3], i);
		int n = SfxCount(setOfs), k;
		for (k = 0; k < n; k++)
		{
			int r;
			if (U16(setOfs + k * 2) == 0)
				continue;
			r = ConvertSfx(i, k, setOfs, sfxPath);
			if (r > 0)
				sfx++;
			else if (r < 0)
				err = 1;
		}
	}
	free(evs);
	evs = NULL;

	/*Samples, once each*/
	snprintf(samplePath, sizeof(samplePath), "%s/samples", ctx->outPath);
	_mkdir(samplePath);
	for (b = 0; b < numSBanks; b++)
	{
		unsigned long sb = OTableEntry(cfg[0], b);
		int n = OTableCount(sb), s;
		for (s = 0; s < n; s++)
		{
			unsigned long h = OTableEntry(sb, s);
			int seen = 0, b2, s2;
			if (!Ok(h, 16) || U32(h + 4) < 1000 || U32(h + 4) > 100000)
				continue;
			for (b2 = 0; b2 <= b && !seen; b2++)
			{
				unsigned long sb2 = OTableEntry(cfg[0], b2);
				int n2 = b2 == b ? s : OTableCount(sb2);
				for (s2 = 0; s2 < n2 && !seen; s2++)
					seen = OTableEntry(sb2, s2) == h;
			}
			if (!seen)
				wavs += DumpSample(h, samplePath);
		}
	}

	printf("SMA: %d song(s), %d sound effect(s), %d sample(s)\n", songs, sfx, wavs);
	if (!WriteSoundFont(ctx->outPath, &presets))
		err = 1;
	return err ? -1 : (songs + sfx > 0);
}
