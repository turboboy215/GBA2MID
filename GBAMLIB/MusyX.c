/*MusyX (by Factor 5)

  Factor 5's macro-driven driver (musyx-technical-reference.md). The program's "table" is the
  project: {u32 objects, ADSR tables, -, FX table, 0, 0, songs, samples}, all offsets from the project.

  Songs are gm2song output behind a 0x410-byte header {u8 initial program[16], program map[128],
  drum program map[128]}: one track list per MIDI channel (0-15) plus a tempo track (16), each a list
  of {u32 delay, s32 pattern} (-1 = end, -2 = loop {u32 target entry offset, u32 delay}). A pattern
  is u16 delay, then events each followed by a u16 delta: note {vel, key, u16 len}, program + note
  {vel, key | 0x80, u16 program, u16 len}, program {0, program}, voices {0, n | 0x80}; a negative
  velocity or FFFF FFFF ends it. 96 ticks per quarter note, the tempo in BPM.

  Every note and sound effect plays an object: a SoundMacro (byte code, opcodes 00-35) or a keymap
  (key -> {sample, pitch, pan, native rate}). Tracks 0-3 play the PSG channels (square 1, square 2,
  wave, noise), the others DirectSound voices; a macro's channel byte (0-3, or 4+ for DirectSound)
  overrides that.

  Output, like the other engines: songN.mid (N = song table index + 1), sfx/sfxN.mid (one note per
  FX table entry, at its key, volume and pan), the samples as WAV in samples/, and one SoundFont.
  MIDI: 96 ticks per quarter note, the BPM as tempo (the driver counts BPM * 96 / 3600 ticks a frame,
  so it is stretched to the 59.73 Hz frame rate). One MIDI track and channel per song track; song
  track 9 (MIDI channel 10) moves to a free channel, so it is not read as a GM drum channel. The
  velocity goes through the sqrt map of the driver's linear volume. A looping song is written up to
  its loop end, with "loopStart"/"loopEnd" markers.
  Bank/program: object id, bank = 4 * kind + id / 128 (kind 0 DirectSound, 1 square, 2 wave,
  3 noise), program = id % 128.

  SoundFont: each object is read like the driver runs it, once per key and velocity range
  (SPLITKEY/SPLITVEL split the zones, KEYMAP gives one zone per key, PLAYMACRO adds a layer):
  STARTSAMPLE/SAMPLEREGION choose the sample (bit 0 = native rate), SETPITCH/ADDPITCH the tuning,
  VOLUME a fixed velocity, SCALEVOL an attenuation, PANNING the pan, PSGDUTY/NOISEPARAM/the wave
  sample the PSG sound. The envelope: FADE in = attack; the frames waited after KEYON up to SILENCE
  = a note of fixed length; WAIT for key-off, then FADE out/SILENCE = the release; SETADSR tables
  and the PSG hardware envelope where there is no fade.

  Not reproduced: vibrato, pitch/pan sweeps, portamento, random pitch and branches, the pulse-width
  synthesiser (a square is used), loop scanning, voice priorities and the echo.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "MusyX.h"
#include "SF2.h"

#define MX_FRAME_HZ			59.7275
#define MX_PPQN				96
#define MX_TRACKS			17
#define MX_MAX_OBJS			4096
#define MX_MAX_SAMPLES		4096
#define MX_MAX_ZONES		512
#define MX_MAX_STEPS		4096
#define MX_ENV_FULL			0xFF00
#define MX_PSG_AMP			3900
#define MX_NOISE_RATE		32768
#define MX_NOISE_LEN		16384
#define MX_LIN_TO_DB		2.5			/*a linear fall to 0 in t: a SoundFont fall that is 40 dB down at t*/
#define MX_LONG				20.0		/*seconds: a voice that only stops when its sample ends*/
#define MX_NO_PITCH			0x7FFFFFFF

enum { KIND_DS, KIND_SQUARE, KIND_WAVE, KIND_NOISE, KIND_COUNT };

static unsigned char* rom;
static unsigned long romLen;
static unsigned long proj;			/*file offset of the project*/
static unsigned long hdr[8];
static int numObjs, numFx, numSongs, numSmps, numAdsr;

/*objects used per kind*/
static unsigned char objUsed[KIND_COUNT][MX_MAX_OBJS];
/*-songsf2: the object behind each preset of the current song: [kind][drum map][program], obj + 1*/
static int songPreset[KIND_COUNT][2][128];

static int Ok(unsigned long ofs, unsigned long n)
{
	return ofs < romLen && n <= romLen - ofs;
}

static unsigned int U8(unsigned long ofs)
{
	return Ok(ofs, 1) ? rom[ofs] : 0;
}

static int S8(unsigned long ofs)
{
	int v = (int)U8(ofs);
	return v >= 128 ? v - 256 : v;
}

static unsigned int U16(unsigned long ofs)
{
	return Ok(ofs, 2) ? ReadLE16(&rom[ofs]) : 0;
}

static int S16(unsigned long ofs)
{
	int v = (int)U16(ofs);
	return v >= 32768 ? v - 65536 : v;
}

/*32-bit values are 2-aligned in macros: read them as two halfwords*/
static unsigned long U32(unsigned long ofs)
{
	return (unsigned long)U16(ofs) | ((unsigned long)U16(ofs + 2) << 16);
}

static long S32(unsigned long ofs)
{
	unsigned long v = U32(ofs);
	return v >= 0x80000000UL ? -(long)(0xFFFFFFFFUL - v) - 1 : (long)v;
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

/*----------------------------------------------------------------------------------------------
  Project*/
static unsigned long ObjOfs(int n)
{
	return proj + U32(proj + hdr[0] + 4UL * n);
}

static unsigned long SmpOfs(int n)
{
	return proj + U32(proj + hdr[7] + 4UL * n);
}

static int FindProject(unsigned long addr)
{
	unsigned long first, n;
	int i;

	if (!IsROMPtr(addr))
		return 0;
	proj = ROMPtrToOfs(addr);
	if (!Ok(proj, 0x24))
		return 0;
	for (i = 0; i < 8; i++)
		hdr[i] = U32(proj + 4UL * i);
	n = romLen - proj;
	if (hdr[0] != 0x20 || !(hdr[0] < hdr[1] && hdr[1] <= hdr[3] && hdr[3] <= hdr[6] && hdr[6] < hdr[7] && hdr[7] < n))
		return 0;
	first = U32(proj + hdr[0]);
	if (first < 0x24 || ((first - 0x20) & 3) != 0 || first > hdr[1])
		return 0;
	numObjs = (int)((first - 0x20) / 4);
	numAdsr = (int)((hdr[3] - hdr[1]) / 4);
	numFx = (int)U32(proj + hdr[3]);
	numSongs = (int)U32(proj + hdr[6]);
	first = U32(proj + hdr[7]);
	if (first < hdr[7] + 4 || ((first - hdr[7]) & 3) != 0)
		return 0;
	numSmps = (int)((first - hdr[7]) / 4);
	if (numObjs > MX_MAX_OBJS || numSmps > MX_MAX_SAMPLES || numFx > 4096 || numSongs > 4096 ||
		hdr[3] + 4 + 8UL * numFx > hdr[6] || hdr[6] + 4 + 4UL * numSongs > hdr[7])
		return 0;
	for (i = 0; i < numObjs; i++)
		if (U32(proj + hdr[0] + 4UL * i) < 0x20 || U32(proj + hdr[0] + 4UL * i) >= hdr[3])
			return 0;
	for (i = 0; i < numSmps; i++)
	{
		unsigned long h = SmpOfs(i);
		if (h < proj + first || !Ok(h, 16) || !Ok(h + 16, U32(h)) || U8(h + 11) > 1)
			return 0;
	}
	return 1;
}

/*The kind of voice an object plays on: its channel byte, else the song track's*/
static int ObjKind(int obj, int trk)
{
	int c;
	if (obj < 0 || obj >= numObjs)
		return KIND_DS;
	c = (int)U8(ObjOfs(obj));
	if (U8(ObjOfs(obj) + 2) == 1)
		c = 0xFF;		/*keymap*/
	if (c <= 3)
		return c <= 1 ? KIND_SQUARE : c == 2 ? KIND_WAVE : KIND_NOISE;
	if (c == 0xFF && trk >= 0 && trk <= 3)
		return trk <= 1 ? KIND_SQUARE : trk == 2 ? KIND_WAVE : KIND_NOISE;
	return KIND_DS;
}

static void SetEventMap(void)
{
	static const unsigned char sizes[0x36] = {
		2, 2, 2, 2, 4, 2, 6, 4, 4, 4, 4, 6, 6, 6, 4, 8,
		6, 2, 10, 6, 4, 4, 6, 6, 6, 6, 2, 2, 4, 6, 8, 2,
		2, 2, 2, 4, 2, 2, 2, 2, 4, 4, 4, 6, 2, 6, 2, 6,
		8, 4, 6, 4, 2, 6 };
	int i;

	memset(EventMap, 0, sizeof(EventMap));
	memset(MUSYX_OP_SIZE, 0, sizeof(MUSYX_OP_SIZE));
	for (i = 0; i < 0x36; i++)
	{
		MUSYX_OP_SIZE[i] = sizes[i];
		EventMap[i] = MUSYX_EVENT_OTHER;
	}
	EventMap[0x00] = MUSYX_EVENT_END;
	EventMap[0x01] = MUSYX_EVENT_END;
	EventMap[0x02] = MUSYX_EVENT_VOLUME;
	EventMap[0x03] = MUSYX_EVENT_KEYON;
	EventMap[0x04] = MUSYX_EVENT_WAIT;
	EventMap[0x05] = MUSYX_EVENT_SILENCE;
	EventMap[0x06] = MUSYX_EVENT_LOOP;
	EventMap[0x07] = MUSYX_EVENT_PANNING;
	EventMap[0x08] = MUSYX_EVENT_SETPITCH;
	EventMap[0x09] = MUSYX_EVENT_ADDPITCH;
	EventMap[0x0D] = MUSYX_EVENT_GOTO;
	EventMap[0x0E] = MUSYX_EVENT_SETADSR;
	EventMap[0x0F] = MUSYX_EVENT_STARTSAMPLE;
	EventMap[0x12] = MUSYX_EVENT_SAMPLEREGION;
	EventMap[0x13] = MUSYX_EVENT_PULSE;
	EventMap[0x14] = MUSYX_EVENT_PULSE;
	EventMap[0x15] = MUSYX_EVENT_FADE;
	EventMap[0x17] = MUSYX_EVENT_SPLITKEY;
	EventMap[0x18] = MUSYX_EVENT_SPLITVEL;
	EventMap[0x19] = MUSYX_EVENT_SPLITRND;
	EventMap[0x1D] = MUSYX_EVENT_KEYMAP;
	EventMap[0x1E] = MUSYX_EVENT_PLAYMACRO;
	EventMap[0x20] = MUSYX_EVENT_PSGDUTY;
	EventMap[0x21] = MUSYX_EVENT_NOISEPARAM;
	EventMap[0x24] = MUSYX_EVENT_PSGENV;
	EventMap[0x2B] = MUSYX_EVENT_IFFLAG;
	EventMap[0x2F] = MUSYX_EVENT_SCALEVOL;
	EventMap[0x31] = MUSYX_EVENT_SETWAVE;
}

/*----------------------------------------------------------------------------------------------
  Instruments: what an object plays, per key and velocity range*/
typedef struct
{
	int lo, hi, vlo, vhi;
	int sample;				/*-1: none (PSG square/noise, pulse)*/
	int fixed;				/*native rate on every key*/
	int region;				/*SAMPLEREGION given*/
	unsigned long rStart, rLen;
	int rLoop, rRev;
	int absPitch;			/*8.8 or MX_NO_PITCH*/
	int pitchOfs;			/*8.8*/
	int duty, noise, psgEnv;
	int vol;				/*fixed volume 0-127, or -1 = note velocity*/
	int scale;				/*SCALEVOL: 256 = unity*/
	int pan;				/*0-127 or -1*/
	int keymap, kmAdd;		/*keymap object or -1*/
	int adsr;				/*ADSR table id or -1*/
	/*envelope (frames)*/
	double attack, hold, decay, release;
	int sustain;			/*centibels*/
	int oneShotEnd;			/*the voice keeps playing until its sample ends*/
	int timed;				/*the note has a fixed length (hold + decay)*/
	/*pitch modulation (8.8 semitones, frames)*/
	int started;			/*a sample or keymap has been started*/
	int unfix;				/*a pitch change after the start: the native rate no longer holds*/
	int vibHalf, vibStep;	/*VIBRATO: triangle, half-period and step per frame*/
	long vibDelay;
	int swStep, swLimit;	/*PITCHSWEEP: saw that wraps at the limit*/
	long swDelay;
	int ptTarget;			/*PORTAMENTO (relative): glide to this offset*/
	long ptFrames, ptDelay;
	int hwFall;				/*PSG hardware envelope falling with this step (0 = none)*/
} MxZone;

typedef struct
{
	MxZone z;
	int phase;				/*0 before KEYON, 1 sounding, 2 released*/
	long frames;			/*since KEYON*/
	long relFrames;			/*since the key-off*/
	long fadeOutAt, fadeOutLen, relFade;
	unsigned long trap;		/*TRAPKEYOFF target, 0 = none*/
	int toSampleEnd;		/*waited for the sample to end (key-off ignored)*/
	long volDropAt;			/*a VOLUME after the note started: when, and the new volume*/
	int volDrop;
} MxWalk;

static MxZone zones[MX_MAX_ZONES];
static int numZones;

static long FadeFrames(unsigned int rate)
{
	return rate == 0 ? 0 : (long)((MX_ENV_FULL + rate - 1) / rate);
}

static double SampleSeconds(int s)
{
	unsigned long h;
	if (s < 0 || s >= numSmps)
		return 0.0;
	h = SmpOfs(s);
	return U16(h + 8) ? (double)U32(h) / U16(h + 8) : 0.0;
}

static int SampleLoops(int s)
{
	unsigned long h;
	if (s < 0 || s >= numSmps)
		return 1;
	h = SmpOfs(s);
	return S32(h + 4) >= 0 && (unsigned long)S32(h + 4) < U32(h);
}

/*End of a path: work out the envelope and keep the zone*/
static void Finish(MxWalk* w, int kind)
{
	MxZone z = w->z;
	int loops;

	if (w->phase == 0 || numZones >= MX_MAX_ZONES)
		return;
	loops = z.region ? z.rLoop : kind == KIND_DS ? SampleLoops(z.sample) : 1;
	if (kind == KIND_DS && z.sample < 0)
		loops = 1;		/*pulse*/
	z.hold = 0.0;
	z.decay = 0.0;
	z.sustain = 0;
	z.timed = 0;
	z.oneShotEnd = 0;
	if (w->phase == 1 && w->fadeOutAt < 0 && (w->frames < 0 || w->toSampleEnd))
	{
		/*no key-off: the voice sounds until its sample ends*/
		z.oneShotEnd = !loops;
		z.release = loops ? 0.3 * MX_FRAME_HZ : MX_LONG * MX_FRAME_HZ;
	}
	else if (w->phase == 1)
	{
		/*SILENCE after a fixed number of frames, key-off or not*/
		long end = w->frames < 0 ? w->fadeOutAt + w->fadeOutLen : w->frames;
		z.timed = 1;
		if (w->fadeOutAt >= 0 && w->fadeOutAt < end)
		{
			z.hold = (double)w->fadeOutAt;
			z.decay = (double)(end - w->fadeOutAt) * MX_LIN_TO_DB;
		}
		else
		{
			z.hold = (double)end;
			z.decay = 1.0;
		}
		z.sustain = 1000;
		z.release = z.hold + z.decay;		/*the key-off does not stop it*/
	}
	else
	{
		if (w->fadeOutAt >= 0)
		{
			z.hold = (double)w->fadeOutAt;
			z.decay = (double)w->fadeOutLen * MX_LIN_TO_DB;
			z.sustain = 1000;
		}
		if (w->relFade >= 0)
			z.release = (double)w->relFade * MX_LIN_TO_DB;
		else if (w->relFrames >= 0)
			z.release = w->relFrames > 0 ? (double)w->relFrames : 0.5;
		else
			z.release = loops ? 0.3 * MX_FRAME_HZ : MX_LONG * MX_FRAME_HZ;
	}

	/*a volume step after the start: hold the first level, then sustain at the second*/
	z.hwFall = 0;
	if (w->volDropAt >= 0 && !z.timed && w->fadeOutAt < 0 &&
		!(kind != KIND_DS && (z.psgEnv & 7) != 0 && !(z.psgEnv & 8)))
	{
		int base = z.vol >= 0 ? z.vol : 127, to = w->volDrop;
		if (kind != KIND_DS)
		{
			base >>= 3;		/*the PSG has 16 levels*/
			to >>= 3;
		}
		if (to < base && base > 0)
		{
			int cb = to <= 0 ? 1000 : (int)floor(-200.0 * log10((double)to / base) + 0.5);
			z.hold = (double)w->volDropAt;
			z.decay = 1.0;
			z.sustain = cb > 1000 ? 1000 : cb;
		}
	}

	/*ADSR table, where the macro has no fades*/
	if (z.adsr >= 0 && z.adsr < numAdsr && w->fadeOutAt < 0 && w->relFade < 0 && !z.timed)
	{
		unsigned long a = proj + U32(proj + hdr[1] + 4UL * z.adsr);
		unsigned int att = U16(a), dec = U16(a + 2), sus = U16(a + 4), rel = U16(a + 6);
		if (sus > MX_ENV_FULL)
			sus = MX_ENV_FULL;
		z.attack = att ? (double)MX_ENV_FULL / att : 0.0;
		z.hold = 0.0;
		z.decay = dec ? (double)(MX_ENV_FULL - sus) / dec * MX_LIN_TO_DB : 0.0;
		z.sustain = sus == 0 ? 1000 : (int)floor(-200.0 * log10(sus / (double)MX_ENV_FULL) + 0.5);
		if (rel)
			z.release = (double)(sus ? sus : MX_ENV_FULL) / rel * MX_LIN_TO_DB;
	}

	/*PSG hardware envelope, where the macro has no fades: steps of n/64 s per level*/
	if (kind != KIND_DS && z.psgEnv > 0 && w->fadeOutAt < 0)
	{
		int step = z.psgEnv & 7;
		if (step != 0)
		{
			if ((z.psgEnv & 8) && (z.psgEnv >> 4) < 15)
				z.attack = (15 - (z.psgEnv >> 4)) * step / 64.0 * MX_FRAME_HZ;
			else if (!(z.psgEnv & 8))
			{
				double fall = 15 * step / 64.0 * MX_FRAME_HZ * MX_LIN_TO_DB;
				if (z.timed)
				{
					/*the hardware fades the note out before its SILENCE*/
					double end = z.hold + 1.0;
					z.hold = 0.0;
					z.decay = fall < end * MX_LIN_TO_DB ? fall : end * MX_LIN_TO_DB;
				}
				else
				{
					/*the level falls one step of 16 at a time: a quieter note ends sooner*/
					int top = z.vol >= 0 ? (z.vol * (z.scale > 0 ? z.scale : 256) / 256) >> 3 : 15;
					z.decay = fall * (top > 15 ? 15 : top < 1 ? 1 : top) / 15.0;
					if (z.vol < 0)
						z.hwFall = step;
				}
				z.sustain = 1000;
			}
		}
	}
	zones[numZones++] = z;
}

static void Walk(MxWalk w, unsigned long pc, int kind, int depth, int layer);

/*Run a PLAYMACRO target as another layer of the same note*/
static void Layer(const MxWalk* from, int obj, int keyAdd, int kind, int depth)
{
	MxWalk w;
	unsigned long o;
	if (obj < 0 || obj >= numObjs || depth > 2)
		return;
	o = ObjOfs(obj);
	if (U8(o + 2) == 1)
		return;
	memset(&w, 0, sizeof(w));
	w.z = from->z;
	w.z.sample = -1;
	w.z.region = 0;
	w.z.keymap = -1;
	w.z.absPitch = MX_NO_PITCH;
	w.z.pitchOfs = keyAdd * 256;
	w.z.vol = -1;
	w.z.scale = 256;
	w.z.pan = -1;
	w.z.adsr = -1;
	w.z.attack = 0.0;
	w.z.psgEnv = 0;
	w.z.started = w.z.unfix = 0;
	w.z.vibStep = w.z.swStep = w.z.ptTarget = 0;
	w.fadeOutAt = w.relFade = -1;
	w.frames = w.relFrames = -1;
	w.volDropAt = -1;
	Walk(w, o + 4, kind, depth + 1, 1);
}

static void Walk(MxWalk w, unsigned long pc, int kind, int depth, int layer)
{
	int steps;

	for (steps = 0; steps < MX_MAX_STEPS; steps++)
	{
		unsigned int op = U8(pc);
		unsigned long next = pc + MUSYX_OP_SIZE[op & 0xFF];
		long t;

		if (op >= 0x36 || !Ok(pc, MUSYX_OP_SIZE[op]))
			break;
		switch (EventMap[op])
		{
		case MUSYX_EVENT_END:
			Finish(&w, kind);
			return;

		case MUSYX_EVENT_VOLUME:
			if (w.phase == 1 && w.frames > 0)
			{
				/*a later volume step: the first one becomes a hold, then the sustain level*/
				if (w.volDropAt < 0 && w.fadeOutAt < 0)
				{
					w.volDropAt = w.frames;
					w.volDrop = (int)U8(pc + 1) & 0x7F;
				}
			}
			else if (w.phase <= 1)
			{
				w.z.vol = (int)U8(pc + 1) & 0x7F;
				w.z.scale = 256;
			}
			break;

		case MUSYX_EVENT_SCALEVOL:
			if (!U8(pc + 1))
				w.z.vol = -1;
			w.z.scale = (int)U16(pc + 4);
			break;

		case MUSYX_EVENT_KEYON:
			if (w.phase == 0)
			{
				w.phase = 1;
				w.frames = 0;
			}
			break;

		case MUSYX_EVENT_WAIT:
		{
			int flags = (int)U8(pc + 1);
			t = S16(pc + 2);
			if (w.phase == 1 && !(flags & 1) && (flags & 4) && t < 0)
				w.toSampleEnd = 1;		/*until the sample ends: the key-off does nothing*/
			else if (w.phase == 1 && ((flags & 1) || t < 0))
			{
				/*held until the key-off (or forever, which ends at the key-off as well here)*/
				w.phase = 2;
				w.frames = -1;
				w.relFrames = 0;
				if (w.trap != 0)
				{
					next = w.trap;
					w.trap = 0;
				}
			}
			else if (t > 0)
			{
				if (flags & 2)
					t /= 2;
				if (w.phase == 1)
					w.frames += t;
				else if (w.phase == 2)
					w.relFrames += t;
			}
			break;
		}

		case MUSYX_EVENT_SILENCE:
			if (w.phase == 1 && w.fadeOutAt >= 0 && w.frames < w.fadeOutAt + w.fadeOutLen && w.frames <= w.fadeOutAt)
				w.frames = w.fadeOutAt + w.fadeOutLen;
			Finish(&w, kind);
			return;

		case MUSYX_EVENT_PANNING:
			w.z.pan = (int)U8(pc + 1) & 0x7F;
			break;

		case MUSYX_EVENT_SETPITCH:
			if (w.z.started)
				w.z.unfix = 1;
			w.z.absPitch = S16(pc + 2);
			w.z.pitchOfs = 0;
			break;

		case MUSYX_EVENT_ADDPITCH:
			if (w.z.started)
				w.z.unfix = 1;
			if (U8(pc + 1) & 1)
				w.z.pitchOfs = S16(pc + 2);
			else
				w.z.pitchOfs += S16(pc + 2);
			break;

		case MUSYX_EVENT_GOTO:
			next = pc + S32(pc + 2);
			break;

		case MUSYX_EVENT_SETADSR:
			w.z.adsr = (int)U16(pc + 2);
			break;

		case MUSYX_EVENT_STARTSAMPLE:
			if (w.phase == 0 || (w.phase == 1 && w.frames == 0))
			{
				int s = (int)U16(pc + 2);
				if (s < numSmps)
				{
					w.z.sample = s;
					w.z.fixed = U8(pc + 1) & 1;
					w.z.started = 1;
					w.z.unfix = 0;
					w.z.region = 0;
					w.z.keymap = -1;
				}
			}
			break;

		case MUSYX_EVENT_SAMPLEREGION:
			if (w.phase == 0 || (w.phase == 1 && w.frames == 0))
			{
				w.z.region = 1;
				w.z.rLoop = (U8(pc + 1) & 0x80) != 0;
				w.z.rRev = (U8(pc + 1) & 0x7F) != 0;
				w.z.rStart = U32(pc + 2);
				w.z.rLen = U32(pc + 6);
			}
			break;

		case MUSYX_EVENT_PULSE:
			if (w.phase == 0)
				w.z.sample = -1;
			break;

		case MUSYX_EVENT_FADE:
		{
			long len = FadeFrames(U16(pc + 2));
			if (U8(pc + 1))
			{
				if (w.phase == 0 || (w.phase == 1 && w.frames == 0))
					w.z.attack = (double)len;
			}
			else if (w.phase == 1)
			{
				w.fadeOutAt = w.frames;
				w.fadeOutLen = len;
			}
			else if (w.phase == 2)
				w.relFade = w.relFrames + len;
			break;
		}

		case MUSYX_EVENT_SPLITKEY:
		case MUSYX_EVENT_SPLITVEL:
		{
			int k = (int)U8(pc + 1);
			int* lo = EventMap[op] == MUSYX_EVENT_SPLITKEY ? &w.z.lo : &w.z.vlo;
			int* hi = EventMap[op] == MUSYX_EVENT_SPLITKEY ? &w.z.hi : &w.z.vhi;
			unsigned long target = pc + S32(pc + 2);
			if (*hi >= k)
			{
				/*keys/velocities >= k jump*/
				MxWalk b = w;
				int* blo = EventMap[op] == MUSYX_EVENT_SPLITKEY ? &b.z.lo : &b.z.vlo;
				if (*blo < k)
					*blo = k;
				if (depth < 24)
					Walk(b, target, kind, depth + 1, layer);
				if (*lo >= k)
					return;
				*hi = k - 1;
			}
			break;
		}

		case MUSYX_EVENT_KEYMAP:
		{
			int obj = (int)U16(pc + 2);
			if (obj < numObjs && U8(ObjOfs(obj) + 2) == 1 && (w.phase == 0 || w.frames == 0))
			{
				w.z.keymap = obj;
				w.z.kmAdd = S16(pc + 4);
				w.z.started = 1;
				w.z.unfix = 0;
				w.z.sample = -1;
				w.z.region = 0;
			}
			break;
		}

		case MUSYX_EVENT_PLAYMACRO:
			if (!layer)
				Layer(&w, (int)U16(pc + 6), S8(pc + 3), kind, depth);
			break;

		case MUSYX_EVENT_PSGDUTY:
			w.z.duty = U8(pc + 1) == 0xFF ? 2 : (int)(U8(pc + 1) & 3);
			break;

		case MUSYX_EVENT_NOISEPARAM:
			w.z.noise = (int)U8(pc + 1);
			break;

		case MUSYX_EVENT_PSGENV:
			w.z.psgEnv = (int)U8(pc + 1);
			break;

		case MUSYX_EVENT_LOOP:
		case MUSYX_EVENT_SPLITRND:
		case MUSYX_EVENT_IFFLAG:
		case MUSYX_EVENT_SETWAVE:
		default:
			if (op == 0x0A && w.phase <= 1)		/*VIBRATO*/
			{
				w.z.vibHalf = (int)U8(pc + 1);
				w.z.vibStep = S16(pc + 2);
				w.z.vibDelay = w.phase == 1 && w.frames > 0 ? w.frames : 0;
				if (w.z.vibStep != 0 && w.z.started)
					w.z.unfix = 1;
			}
			else if (op == 0x0B && w.phase <= 1 && w.z.swStep == 0)		/*PITCHSWEEP*/
			{
				w.z.swStep = S16(pc + 2);
				w.z.swLimit = S16(pc + 4);
				w.z.swDelay = w.phase == 1 && w.frames > 0 ? w.frames : 0;
				if ((w.z.swStep > 0) != (w.z.swLimit > 0) || w.z.swLimit == 0)
					w.z.swStep = 0;
				if (w.z.swStep != 0 && w.z.started)
					w.z.unfix = 1;
			}
			else if (op == 0x0C && w.phase <= 1 && !(U8(pc + 1) & 1))		/*PORTAMENTO, relative*/
			{
				w.z.ptTarget += S16(pc + 2);
				w.z.ptFrames = (long)U16(pc + 4);
				w.z.ptDelay = w.phase == 1 && w.frames > 0 ? w.frames : 0;
				if (w.z.started)
					w.z.unfix = 1;
			}
			else if (op == 0x1A && w.phase <= 1)		/*MODOFF*/
			{
				int mask = (int)U8(pc + 1);
				if (mask & 1)
					w.z.vibStep = 0;
				if (mask & 0x0C)
					w.z.swStep = 0;
			}
			else if (op == 0x10)		/*TRAPKEYOFF*/
				w.trap = pc + S32(pc + 2);
			else if (op == 0x11)
				w.trap = 0;
			else if (op == 0x2E && w.phase == 1)		/*KEYOFF on itself*/
			{
				w.phase = 2;
				w.frames = -1;
				w.relFrames = 0;
			}
			break;
		}
		pc = next;
	}
	Finish(&w, kind);		/*a macro that never ends: it holds until the key-off*/
}

/*All zones of object obj played on a kind of voice; returns the count*/
static int BuildZones(int obj, int kind)
{
	unsigned long o;
	MxWalk w;

	numZones = 0;
	if (obj < 0 || obj >= numObjs)
		return 0;
	o = ObjOfs(obj);
	memset(&w, 0, sizeof(w));
	w.z.lo = 0;
	w.z.hi = 127;
	w.z.vlo = 1;
	w.z.vhi = 127;
	w.z.sample = -1;
	w.z.keymap = -1;
	w.z.absPitch = MX_NO_PITCH;
	w.z.vol = -1;
	w.z.scale = 256;
	w.z.pan = -1;
	w.z.adsr = -1;
	w.z.duty = 2;
	w.fadeOutAt = w.relFade = -1;
	w.frames = w.relFrames = -1;
	w.volDropAt = -1;
	if (U8(o + 2) == 1)
	{
		/*a keymap played directly*/
		w.z.keymap = obj;
		w.z.kmAdd = 0;
		w.phase = 1;
		Finish(&w, kind);
		return numZones;
	}
	Walk(w, o + 4, kind, 0, 0);
	return numZones;
}

/*How long a sound effect sounds, in seconds*/
static double ObjSeconds(int obj, int kind, int key)
{
	double sec = 0.0;
	int i;
	BuildZones(obj, kind);
	for (i = 0; i < numZones; i++)
	{
		const MxZone* z = &zones[i];
		double s;
		if (key < z->lo || key > z->hi)
			continue;
		if (z->timed)
			s = (z->attack + z->hold + z->decay / MX_LIN_TO_DB) / MX_FRAME_HZ;
		else if (z->oneShotEnd && z->sample >= 0)
			s = SampleSeconds(z->sample);
		else if (z->keymap >= 0)
		{
			unsigned long km = ObjOfs(z->keymap);
			int idx = key + z->kmAdd;
			s = 1.0;
			if (idx >= 0 && idx < (int)U16(km + 4) && !SampleLoops((int)U16(km + 6 + 8UL * idx)))
				s = SampleSeconds((int)U16(km + 6 + 8UL * idx));
		}
		else
			s = 1.0;
		if (s > sec)
			sec = s;
	}
	return sec <= 0.0 ? 1.0 : sec > 30.0 ? 30.0 : sec;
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
} MxEv;

static MxEv* evs;
static unsigned long numEvs, capEvs, evSeq;

static void AddEv(int trk, unsigned long time, int order, const unsigned char* d, int len)
{
	if (numEvs >= capEvs)
	{
		unsigned long cap = capEvs ? capEvs * 2 : 16384;
		MxEv* bigger = (MxEv*)realloc(evs, cap * sizeof(MxEv));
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
	const MxEv* x = (const MxEv*)a;
	const MxEv* y = (const MxEv*)b;
	if (x->trk != y->trk)
		return x->trk < y->trk ? -1 : 1;
	if (x->time != y->time)
		return x->time < y->time ? -1 : 1;
	if (x->order != y->order)
		return x->order < y->order ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static unsigned int lastBpm;

/*BPM * 96 / 3600 ticks a frame (the driver assumes 60 frames a second)*/
static void AddTempo(unsigned long time, unsigned int bpm)
{
	unsigned char e[6];
	unsigned long us;
	if (bpm == 0 || bpm == lastBpm)
		return;
	lastBpm = bpm;
	us = (unsigned long)(60e6 / bpm * 60.0 / MX_FRAME_HZ + 0.5);
	e[0] = 0xFF;
	e[1] = 0x51;
	e[2] = 3;
	e[3] = (unsigned char)(us >> 16);
	e[4] = (unsigned char)(us >> 8);
	e[5] = (unsigned char)us;
	AddEv(0, time, 0, e, 6);
}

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
	unsigned char head[14] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 0, 0, MX_PPQN };
	unsigned long i = 0;
	int t, ok = 1;
	FILE* f;

	qsort(evs, numEvs, sizeof(MxEv), CompareEvs);
	if ((f = OpenOutFile(fileName)) == NULL)
		return -1;
	head[11] = (unsigned char)(numTrk + 1);
	ok &= fwrite(head, 1, 14, f) == 14;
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
  Songs*/
typedef struct
{
	int trk, midi, songTrk;
	int bank, prog;			/*last written, -1 = none*/
	int program;			/*song program (0-127)*/
} MxTrack;

static unsigned long songBase, gm;		/*the song and its gm2song part*/

static unsigned long TrackList(int n)
{
	unsigned long o = U32(gm + U32(gm) + 4UL * n);
	return o == 0 ? 0 : gm + o;
}

static unsigned long Pattern(long n)
{
	return gm + U32(gm + U32(gm + 4) + 4UL * (unsigned long)n);
}

/*The object a song program plays on a track (MIDI channel 10 uses the drum map)*/
static int SongObject(int songTrk, int program)
{
	unsigned long map = songBase + (songTrk == 9 ? 0x210 : 0x10);
	return (int)U16(map + 4UL * (program & 0x7F));
}

static void NoteOn(MxTrack* t, unsigned long time, unsigned long end, int key, int vel, unsigned int len)
{
	int obj = SongObject(t->songTrk, t->program), kind, bank, prog;
	unsigned long off;

	if (len == 0 || obj >= numObjs || key > 127)
		return;
	kind = ObjKind(obj, t->songTrk);
	if (sf2PerSong)
	{
		/*the song's own program number; the drum map gets the next bank*/
		bank = kind * 4 + (t->songTrk == 9);
		prog = t->program & 127;
		songPreset[kind][t->songTrk == 9][prog] = obj + 1;
	}
	else
	{
		bank = kind * 4 + (obj >> 7);
		prog = obj & 127;
		objUsed[kind][obj] = 1;
	}
	if (bank != t->bank || prog != t->prog)
	{
		AddShort(t->trk, time, 1, 0xB0 | t->midi, 0, bank);
		AddShort(t->trk, time, 1, 0xB0 | t->midi, 32, 0);
		AddShort(t->trk, time, 1, 0xC0 | t->midi, prog, 0);
		t->bank = bank;
		t->prog = prog;
	}
	off = len == 0xFFFF ? end : time + len;
	if (off > end && end > time)
		off = end;
	AddShort(t->trk, time, 2, 0x90 | t->midi, key, MidiLevel(vel) > 0 ? MidiLevel(vel) : 1);
	AddShort(t->trk, off, 0, 0x80 | t->midi, key, 0);
}

/*Play the events of a pattern starting at tick start; stop before tick stopAt (0 = no limit)*/
static void PlayPattern(MxTrack* t, unsigned long p, unsigned long start, unsigned long stopAt, unsigned long end, int tempo)
{
	unsigned long tick = start;
	int n;

	for (n = 0; n < 200000 && Ok(p, 4); n++)
	{
		unsigned int dt = U16(p);
		int v;
		if (dt == 0xFFFF && U16(p + 2) == 0xFFFF)
			break;
		tick += dt;
		if (stopAt != 0 && tick >= stopAt)
			break;
		if (tempo)
		{
			AddTempo(tick, U16(p + 2));
			p += 4;
			continue;
		}
		v = S8(p + 2);
		if (v < 0)
			break;
		if (v == 0)
		{
			if (!(U8(p + 3) & 0x80))
				t->program = (int)U8(p + 3) & 0x7F;
			p += 4;
		}
		else if (U8(p + 3) & 0x80)
		{
			t->program = (int)U16(p + 4) & 0x7F;
			NoteOn(t, tick, end, (int)U8(p + 3) & 0x7F, v, U16(p + 6));
			p += 8;
		}
		else
		{
			NoteOn(t, tick, end, (int)U8(p + 3), v, U16(p + 4));
			p += 6;
		}
	}
}

/*The last tick a pattern starting at start sounds (note ends included, held notes not)*/
static unsigned long PatternEnd(unsigned long p, unsigned long start, int tempo)
{
	unsigned long tick = start, end = start;
	int n;
	for (n = 0; n < 200000 && Ok(p, 4); n++)
	{
		unsigned int dt = U16(p);
		int v;
		if (dt == 0xFFFF && U16(p + 2) == 0xFFFF)
			break;
		tick += dt;
		if (tick > end)
			end = tick;
		if (tempo)
		{
			p += 4;
			continue;
		}
		v = S8(p + 2);
		if (v < 0)
			break;
		if (v == 0)
			p += 4;
		else
		{
			unsigned int len = U16(p + ((U8(p + 3) & 0x80) ? 6 : 4));
			if (len != 0xFFFF && tick + len > end)
				end = tick + len;
			p += (U8(p + 3) & 0x80) ? 8 : 6;
		}
	}
	return end;
}

/*Walk a track list. emit = 0 only measures: returns the tick of its end or loop jump, and the loop
  start in *loopTick (or ULONG_MAX). emit = 1 plays it, looping, up to stopAt.*/
static unsigned long WalkTrack(MxTrack* t, unsigned long list, int tempo, int emit, unsigned long stopAt,
	unsigned long* loopTick)
{
	unsigned long p = list, tick = 0, jumpDelay = 0, patEnd = 0;
	int n, jumped = 0, jumps = 0;

	if (loopTick != NULL)
		*loopTick = 0xFFFFFFFFUL;
	for (n = 0; n < 100000 && Ok(p, 8); n++)
	{
		long pat = S32(p + 4);
		unsigned long dly = jumped ? jumpDelay : U32(p);
		jumped = 0;
		if (pat == -2)
		{
			unsigned long target = list + U32(p + 8), q, tt = 0;
			tick += dly;
			for (q = list; q <= target && Ok(q, 8); q += 8)
				tt += U32(q);
			if (loopTick != NULL && tt >= U32(p + 12))
				*loopTick = tt - U32(p + 12);
			if (!emit || stopAt == 0 || tick >= stopAt || jumps++ > 10000 || target >= p)
				return tick;
			/*jump: the target entry follows after the loop's delay instead of its own*/
			jumpDelay = U32(p + 12);
			jumped = 1;
			p = target;
			continue;
		}
		tick += dly;
		if (pat == -1)
			return tick > patEnd ? tick : patEnd;		/*a track may end before its last pattern does*/
		if (!emit)
		{
			unsigned long e = PatternEnd(Pattern(pat), tick, tempo);
			if (e > patEnd)
				patEnd = e;
		}
		if (emit && (stopAt == 0 || tick < stopAt))
			PlayPattern(t, Pattern(pat), tick, stopAt, stopAt, tempo);
		p += 8;
	}
	return tick;
}

/*Convert song n; returns 1 written, 0 nothing, -1 error*/
static int ConvertSong(int n, const char* fileName)
{
	MxTrack tr[16];
	unsigned long list[MX_TRACKS], loopAt[MX_TRACKS], len, songEnd = 0, loopStart = 0xFFFFFFFFUL;
	int i, numTrk = 0, usedChan[16], anyLoop = 0;

	songBase = proj + U32(proj + hdr[6] + 4 + 4UL * n);
	gm = songBase + 0x410;
	if (!Ok(gm, 0x50) || U32(gm) >= 0x1000 || U32(gm + 4) >= 0x100000)
		return 0;

	/*first pass: lengths and the loop*/
	for (i = 0; i < MX_TRACKS; i++)
	{
		list[i] = TrackList(i);
		if (list[i] == 0 || !Ok(list[i], 8))
		{
			list[i] = 0;
			continue;
		}
		len = WalkTrack(NULL, list[i], i == 16, 0, 0, &loopAt[i]);
		if (len > songEnd)
			songEnd = len;
		if (loopAt[i] != 0xFFFFFFFFUL)
		{
			anyLoop = 1;
			if (loopAt[i] < loopStart)
				loopStart = loopAt[i];
		}
	}
	if (songEnd == 0)
		return 0;

	/*MIDI channels: song track = channel, track 9 moves to a free channel*/
	memset(usedChan, 0, sizeof(usedChan));
	for (i = 0; i < 16; i++)
		if (list[i] != 0)
			usedChan[i] = 1;

	numEvs = 0;
	evSeq = 0;
	lastBpm = 0;
	AddTempo(0, U32(gm + 8));
	for (i = 0; i < 16; i++)
	{
		MxTrack* t = &tr[i];
		if (list[i] == 0)
			continue;
		memset(t, 0, sizeof(*t));
		t->songTrk = i;
		t->trk = ++numTrk;
		t->midi = i;
		if (i == 9)
		{
			int c;
			for (c = 15; c >= 0; c--)
				if (c != 9 && !usedChan[c])
				{
					t->midi = c;
					usedChan[c] = 1;
					break;
				}
		}
		t->bank = t->prog = -1;
		t->program = (int)U8(songBase + i) & 0x7F;
		AddShort(t->trk, 0, 1, 0xB0 | t->midi, 7, 127);
		AddShort(t->trk, 0, 1, 0xB0 | t->midi, 10, 64);
		WalkTrack(t, list[i], 0, 1, songEnd, NULL);
	}
	if (list[16] != 0)
		WalkTrack(&tr[0], list[16], 1, 1, songEnd, NULL);
	if (anyLoop && loopStart < songEnd)
	{
		AddMarker(loopStart, "loopStart");
		AddMarker(songEnd, "loopEnd");
	}
	return WriteMidi(fileName, numTrk);
}

/*A sound effect: one note of its object at the FX table's key, volume and pan*/
static int ConvertFx(int n, const char* fileName)
{
	unsigned long e = proj + hdr[3] + 4 + 8UL * n;
	int obj = (int)U16(e), chan = (int)U8(e + 4), vol = (int)U8(e + 5), pan = (int)U8(e + 6), key = (int)U8(e + 7);
	int kind, bank, prog;
	unsigned long ticks;

	if (obj >= numObjs)
		return 0;
	kind = chan <= 3 ? (chan <= 1 ? KIND_SQUARE : chan == 2 ? KIND_WAVE : KIND_NOISE) : ObjKind(obj, -1);
	bank = kind * 4 + (obj >> 7);
	prog = obj & 127;
	objUsed[kind][obj] = 1;
	if (key > 127)
		key = 60;
	if (vol > 127)
		vol = 127;
	if (pan > 127)
		pan = 64;
	ticks = (unsigned long)(ObjSeconds(obj, kind, key) * MX_PPQN * 2 + 0.5);		/*120 BPM*/
	if (ticks == 0)
		ticks = 1;

	numEvs = 0;
	evSeq = 0;
	lastBpm = 0;
	AddTempo(0, 120);
	AddShort(1, 0, 1, 0xB0, 7, 127);
	AddShort(1, 0, 1, 0xB0, 10, pan);
	AddShort(1, 0, 1, 0xB0, 0, bank);
	AddShort(1, 0, 1, 0xB0, 32, 0);
	AddShort(1, 0, 1, 0xC0, prog, 0);
	AddShort(1, 0, 2, 0x90, key, MidiLevel(vol) > 0 ? MidiLevel(vol) : 1);
	AddShort(1, ticks, 0, 0x80, key, 0);
	return WriteMidi(fileName, 1);
}

/*----------------------------------------------------------------------------------------------
  Samples and SoundFont*/
static int DumpSample(int s, const char* samplePath)
{
	unsigned long h = SmpOfs(s), len = U32(h), k;
	long ls = S32(h + 4);
	unsigned char* data;
	char fileName[1100];
	int ok, wave = U8(h + 11) == 1;
	unsigned long n = wave ? len * 2 : len;

	if (len == 0 || U16(h + 8) == 0)
		return 0;
	data = (unsigned char*)malloc(n);
	if (data == NULL)
		return 0;
	for (k = 0; k < n; k++)
	{
		if (wave)
		{
			int v = k & 1 ? rom[h + 16 + k / 2] & 15 : rom[h + 16 + k / 2] >> 4;
			data[k] = (unsigned char)(v * 17);
		}
		else
			data[k] = (unsigned char)(rom[h + 16 + k] ^ 0x80);		/*the driver's samples are signed*/
	}
	snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(h));
	if (wave)
		ok = WriteWAV8(fileName, data, n, 32 * 440, 1, 0, n - 1);
	else
		ok = WriteWAV8(fileName, data, n, U16(h + 8), ls >= 0 && (unsigned long)ls < len, ls >= 0 ? (unsigned long)ls : 0, len - 1);
	free(data);
	return ok;
}

static unsigned long smpKey[MX_MAX_SAMPLES * 2];
static unsigned long smpKey2[MX_MAX_SAMPLES * 2];
static int smpIndex[MX_MAX_SAMPLES * 2], numSmpKeys;

static int FindSmp(unsigned long key, unsigned long key2)
{
	int i;
	for (i = 0; i < numSmpKeys; i++)
		if (smpKey[i] == key && smpKey2[i] == key2)
			return smpIndex[i];
	return -2;
}

static int KeepSmp(unsigned long key, unsigned long key2, int idx)
{
	if (idx >= 0 && numSmpKeys < MX_MAX_SAMPLES * 2)
	{
		smpKey[numSmpKeys] = key;
		smpKey2[numSmpKeys] = key2;
		smpIndex[numSmpKeys++] = idx;
	}
	return idx;
}

/*A DirectSound sample (or a region of it); *looped and *root are set*/
static int PcmSample(SF2File* sf, const MxZone* z, int s, int* looped, int* root, unsigned long* rate)
{
	unsigned long h = SmpOfs(s), len = U32(h), start = 0, n, ls = 0, k, key2;
	long l = S32(h + 4);
	int16_t* data;
	char name[32];
	int idx, wave = U8(h + 11) == 1, rev = 0;

	*root = (int)U8(h + 10) & 0x7F;
	*rate = U16(h + 8);
	if (wave)
	{
		/*a Game Boy wave: one cycle, looped*/
		*looped = 1;
		*root = 81 - (len > 16 ? 12 : 0);
		*rate = 32 * 440;
		if ((idx = FindSmp(h, 0xFFFFFFFFUL)) != -2)
			return idx;
		n = len * 2;
		data = (int16_t*)malloc((n * 4) * sizeof(int16_t));
		if (data == NULL)
			return -1;
		for (k = 0; k < n * 4; k++)
		{
			unsigned long j = k % n;
			int v = j & 1 ? rom[h + 16 + j / 2] & 15 : rom[h + 16 + j / 2] >> 4;
			data[k] = (int16_t)((2 * v - 15) * MX_PSG_AMP / 15);
		}
		snprintf(name, sizeof(name), "Wave %08lX", OfsToPtr(h));
		idx = SF2AddSample(sf, name, data, n * 4, *rate, *root, 0, 0, n * 4);
		free(data);
		return KeepSmp(h, 0xFFFFFFFFUL, idx);
	}
	*looped = l >= 0 && (unsigned long)l < len;
	ls = *looped ? (unsigned long)l : 0;
	if (z != NULL && z->region)
	{
		start = z->rStart < len ? z->rStart : 0;
		len = z->rLen > 0 && start + z->rLen <= len ? z->rLen : len - start;
		*looped = z->rLoop;
		ls = 0;
		rev = z->rRev;
	}
	if (len == 0 || *rate == 0)
		return -1;
	key2 = len | ((unsigned long)rev << 31) | ((unsigned long)*looped << 30);
	if ((idx = FindSmp(h + start, key2)) != -2)
		return idx;
	data = (int16_t*)malloc((len + 8) * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (k = 0; k < len; k++)
	{
		unsigned long j = rev ? start + len - 1 - k : start + k;
		data[k] = (int16_t)((signed char)rom[h + 16 + j] * 256);
	}
	for (k = 0; *looped && k < 8; k++)
		data[len + k] = data[ls + (k % (len - ls))];
	snprintf(name, sizeof(name), "Smp %08lX", OfsToPtr(h) + start);
	idx = SF2AddSample(sf, name, data, *looped ? len + 8 : len, *rate, *root, 0, *looped ? ls : 0, len);
	free(data);
	return KeepSmp(h + start, key2, idx);
}

static int SquareSample(SF2File* sf, int duty)
{
	static const int high[4] = { 4, 8, 16, 24 };
	int16_t data[128];
	char name[32];
	int i, idx;
	if ((idx = FindSmp(0xF0000000UL | (unsigned long)duty, 0)) != -2)
		return idx;
	for (i = 0; i < 128; i++)
		data[i] = (int16_t)((i % 32) < high[duty & 3] ? MX_PSG_AMP : -MX_PSG_AMP);
	snprintf(name, sizeof(name), "Square %d", duty & 3);
	return KeepSmp(0xF0000000UL | (unsigned long)duty, 0, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

/*Game Boy noise with an NR43 value*/
static int NoiseSample(SF2File* sf, int nr43)
{
	int16_t* data;
	unsigned int lfsr = 0x7FFF;
	int r = nr43 & 7, sh = nr43 >> 4, narrow = (nr43 & 8) != 0;
	double freq = 524288.0 / (r ? r : 0.5) / pow(2.0, sh + 1), phase = 0.0;
	char name[32];
	int i, idx;
	if ((idx = FindSmp(0xD0000000UL | (unsigned long)nr43, 0)) != -2)
		return idx;
	data = (int16_t*)malloc(MX_NOISE_LEN * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (i = 0; i < MX_NOISE_LEN; i++)
	{
		phase += freq / MX_NOISE_RATE;
		while (phase >= 1.0)
		{
			int bit = (lfsr ^ (lfsr >> 1)) & 1;
			phase -= 1.0;
			lfsr = (lfsr >> 1) | (bit << 14);
			if (narrow)
				lfsr = (lfsr & ~0x40u) | (bit << 6);
		}
		data[i] = (int16_t)((lfsr & 1) ? -MX_PSG_AMP : MX_PSG_AMP);
	}
	snprintf(name, sizeof(name), "Noise %02X", nr43 & 0xFF);
	idx = SF2AddSample(sf, name, data, MX_NOISE_LEN, MX_NOISE_RATE, 60, 0, 0, MX_NOISE_LEN);
	free(data);
	return KeepSmp(0xD0000000UL | (unsigned long)nr43, 0, idx);
}

static int TimeCents(double frames)
{
	double sec = frames / MX_FRAME_HZ;
	int tc;
	if (sec <= 0.001)
		return -12000;
	tc = (int)floor(1200.0 * log(sec) / log(2.0) + 0.5);
	return tc < -12000 ? -12000 : tc > 8000 ? 8000 : tc;
}

static int AbsCents(double hz)
{
	int c = (int)floor(1200.0 * log(hz / 8.176) / log(2.0) + 0.5);
	return c < -16000 ? -16000 : c > 4500 ? 4500 : c;
}

static int PitchCents(double v)
{
	int c = (int)floor(v * 100.0 / 256.0 + 0.5);
	return c < -12000 ? -12000 : c > 12000 ? 12000 : c;
}

/*Vibrato (vibrato LFO), a glide or slow sweep (modulation envelope), a fast sweep (modulation LFO)*/
static void WriteModulation(SF2File* sf, const MxZone* z)
{
	int envDone = 0;
	if (z->vibStep != 0)
	{
		/*a triangle of period 2*(half+1) frames, swinging step*(half+1)/2 either way*/
		int depth = PitchCents(fabs((double)z->vibStep) * (z->vibHalf + 1) / 2.0);
		if (depth > 0)
		{
			SF2InstGen(sf, 6, depth);		/*vibLfoToPitch*/
			SF2InstGen(sf, 24, AbsCents(MX_FRAME_HZ / (2.0 * (z->vibHalf + 1))));		/*freqVibLFO*/
			if (z->vibDelay > 0)
				SF2InstGen(sf, 23, TimeCents((double)z->vibDelay));		/*delayVibLFO*/
		}
	}
	if (z->ptTarget != 0)
	{
		SF2InstGen(sf, 7, PitchCents(z->ptTarget));		/*modEnvToPitch*/
		if (z->ptDelay > 0)
			SF2InstGen(sf, 25, TimeCents((double)z->ptDelay));
		SF2InstGen(sf, 26, TimeCents((double)z->ptFrames));		/*the glide*/
		SF2InstGen(sf, 30, 8000);		/*keep the pitch through the release*/
		envDone = 1;
	}
	if (z->swStep != 0)
	{
		double period = (double)z->swLimit / z->swStep;		/*frames per wrap*/
		if (period >= 30.0 && !envDone)
		{
			/*slow: one rise over the note*/
			SF2InstGen(sf, 7, PitchCents(z->swLimit));
			if (z->swDelay > 0)
				SF2InstGen(sf, 25, TimeCents((double)z->swDelay));
			SF2InstGen(sf, 26, TimeCents(period));
			SF2InstGen(sf, 30, 8000);
		}
		else if (period < 30.0)
		{
			/*fast: a triangle around the middle of the saw*/
			SF2InstGen(sf, 5, PitchCents(z->swLimit / 2.0));		/*modLfoToPitch*/
			SF2InstGen(sf, 22, AbsCents(MX_FRAME_HZ / (period > 1.0 ? period : 1.0)));		/*freqModLFO*/
			if (z->swDelay > 0)
				SF2InstGen(sf, 21, TimeCents((double)z->swDelay));
		}
	}
}

/*One SoundFont zone; returns 1 if written*/
static int WriteZone(SF2File* sf, const MxZone* z, int kind, int lo, int hi, int sample, int fixed, int pitch, int pan)
{
	int idx = -1, looped = 1, root = 60, tune = 0, scaleTuning = 100, cb = 0;
	unsigned long rate = 0;

	if (kind == KIND_SQUARE || (kind == KIND_DS && sample < 0))
	{
		idx = SquareSample(sf, z->duty);
		root = 69;
	}
	else if (kind == KIND_NOISE)
	{
		idx = NoiseSample(sf, z->noise);
		scaleTuning = 0;
	}
	else if (kind == KIND_WAVE)
	{
		if (sample < 0 || U8(SmpOfs(sample) + 11) != 1)
			return 0;		/*the wave channel plays its wave RAM: nothing loaded*/
		idx = PcmSample(sf, NULL, sample, &looped, &root, &rate);
	}
	else
	{
		idx = PcmSample(sf, z, sample, &looped, &root, &rate);
		if (fixed && !z->unfix)
			scaleTuning = 0;
	}
	if (idx < 0)
		return 0;

	if (z->absPitch != MX_NO_PITCH && scaleTuning != 0)
	{
		/*SETPITCH: every key plays this pitch*/
		scaleTuning = 0;
		tune = (int)floor((z->absPitch - root * 256) * 100.0 / 256.0 + 0.5);
	}
	else if (scaleTuning != 0)
		tune = (int)floor(pitch * 100.0 / 256.0 + 0.5);
	if (z->swStep != 0 && (double)z->swLimit / z->swStep < 30.0)
		tune += PitchCents(z->swLimit / 2.0);

	SF2NewInstZone(sf);
	SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);
	if (z->vlo > 1 || z->vhi < 127)
		SF2InstGenRange(sf, 44, z->vlo, z->vhi);		/*velRange*/
	if (z->vol >= 0)
		SF2InstGen(sf, 47, MidiLevel(z->vol) > 0 ? MidiLevel(z->vol) : 1);		/*fixed velocity*/
	if (z->scale > 0 && z->scale < 256)
		cb = (int)floor(-200.0 * log10(z->scale / 256.0) + 0.5);
	else if (z->scale == 0)
		cb = 960;
	if (cb > 0)
		SF2InstGen(sf, SF2_GEN_ATTENUATION, cb > 1440 ? 1440 : cb);
	if (pan >= 0)
		SF2InstGen(sf, SF2_GEN_PAN, (pan - 64) * 500 / 64);
	SF2InstGen(sf, SF2_GEN_ATTACK_VOL, TimeCents(z->attack));
	if (z->hold > 0.0)
		SF2InstGen(sf, SF2_GEN_HOLD_VOL, TimeCents(z->hold));
	SF2InstGen(sf, SF2_GEN_DECAY_VOL, TimeCents(z->decay > 0.0 ? z->decay : 1.0));
	SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, z->sustain);
	SF2InstGen(sf, SF2_GEN_RELEASE_VOL, TimeCents(z->release));
	if (tune / 100 != 0)
		SF2InstGen(sf, SF2_GEN_COARSE_TUNE, tune / 100);
	if (tune % 100 != 0)
		SF2InstGen(sf, SF2_GEN_FINE_TUNE, tune % 100);
	if (scaleTuning != 100)
		SF2InstGen(sf, SF2_GEN_SCALE_TUNING, scaleTuning);
	WriteModulation(sf, z);
	SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, looped ? 1 : 0);
	SF2InstGen(sf, SF2_GEN_ROOT_KEY, root);
	SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
	return 1;
}

/*The zones of object obj on a kind of voice*/
static int AddObjectZones(SF2File* sf, int obj, int kind)
{
	MxZone list[MX_MAX_ZONES];
	int n = BuildZones(obj, kind), i, written = 0;

	memcpy(list, zones, n * sizeof(MxZone));
	for (i = 0; i < n; i++)
	{
		const MxZone* z = &list[i];
		if (z->keymap >= 0)
		{
			/*one zone per key: the entry key + add picks {sample, pitch, pan, native rate}*/
			unsigned long km = ObjOfs(z->keymap);
			int count = (int)U16(km + 4), key;
			for (key = z->lo; key <= z->hi; key++)
			{
				int e = key + z->kmAdd, s, pan;
				unsigned long ent;
				if (e < 0 || e >= count)
					continue;
				ent = km + 6 + 8UL * e;
				s = (int)U16(ent);
				if (s >= numSmps)
					continue;
				pan = z->pan >= 0 ? z->pan : 64;
				pan += S8(ent + 4);
				pan = pan < 0 ? 0 : pan > 127 ? 127 : pan;
				written += WriteZone(sf, z, kind == KIND_WAVE ? KIND_WAVE : KIND_DS, key, key, s, U8(ent + 6) != 0 && !z->unfix,
					z->pitchOfs + S16(ent + 2), z->pan >= 0 || S8(ent + 4) != 0 ? pan : -1);
			}
		}
		else if (z->hwFall > 0)
		{
			/*the PSG envelope starts at the note's level and falls at a fixed speed:
			  one zone per starting level, by velocity*/
			int m = z->vlo, scale = z->scale > 0 ? z->scale : 256;
			while (m <= z->vhi)
			{
				MxZone zz = *z;
				int g = 0, top, m2;
				while (g < 127 && MidiLevel(g + 1) <= m)
					g++;
				top = (g * scale / 256) >> 3;
				if (top > 15)
					top = 15;
				m2 = m;
				for (;;)
				{
					int g2 = 0, t2;
					if (m2 + 1 > z->vhi)
						break;
					while (g2 < 127 && MidiLevel(g2 + 1) <= m2 + 1)
						g2++;
					t2 = (g2 * scale / 256) >> 3;
					if ((t2 > 15 ? 15 : t2) != top)
						break;
					m2++;
				}
				zz.vlo = m;
				zz.vhi = m2;
				zz.decay = 15 * z->hwFall / 64.0 * MX_FRAME_HZ * MX_LIN_TO_DB * (top < 1 ? 1 : top) / 15.0;
				written += WriteZone(sf, &zz, kind, z->lo, z->hi, z->sample, z->fixed, z->pitchOfs, z->pan);
				m = m2 + 1;
			}
		}
		else
			written += WriteZone(sf, z, kind, z->lo, z->hi, z->sample, z->fixed, z->pitchOfs, z->pan);
	}
	return written;
}

static int WriteSoundFont(const char* outPath, const char* fileBase, int perSong, int* numPresets)
{
	static const char* const kindName[KIND_COUNT] = { "Obj", "Square", "Wave", "Noise" };
	char sfName[512], sf2Path[1100], name[32];
	size_t len, i;
	SF2File* sf;
	int k, o, inst, ok;

	len = strlen(outPath);
	if (fileBase != NULL)
		snprintf(sfName, sizeof(sfName), "%s", fileBase);
	else if (len == 0 || len >= sizeof(sfName))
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
	for (k = 0; perSong && k < KIND_COUNT; k++)
	{
		int d, p;
		for (d = 0; d < 2; d++)
			for (p = 0; p < 128; p++)
			{
				o = songPreset[k][d][p] - 1;
				if (o < 0)
					continue;
				snprintf(name, sizeof(name), "%s%s %d (obj %d)", d ? "Drum " : "", k == KIND_DS ? "Prog" : kindName[k], p, o);
				inst = SF2NewInstrument(sf, name);
				AddObjectZones(sf, o, k);
				if (SF2InstZoneCount(sf, inst) == 0)
				{
					SF2DropInstrument(sf);
					continue;
				}
				SF2AddPreset(sf, name, p, k * 4 + d, inst);
				(*numPresets)++;
			}
	}
	for (k = 0; !perSong && k < KIND_COUNT; k++)
		for (o = 0; o < numObjs; o++)
		{
			if (!objUsed[k][o])
				continue;
			snprintf(name, sizeof(name), "%s %d", kindName[k], o);
			inst = SF2NewInstrument(sf, name);
			AddObjectZones(sf, o, k);
			if (SF2InstZoneCount(sf, inst) == 0)
			{
				SF2DropInstrument(sf);
				continue;
			}
			SF2AddPreset(sf, name, o & 127, k * 4 + (o >> 7), inst);
			(*numPresets)++;
		}
	ok = SF2Write(sf, sf2Path);
	SF2Free(sf);
	if (ok)
		printf("SoundFont: %d preset(s) written to %s\n", *numPresets, sf2Path);
	return ok;
}

int MusyXProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	char samplePath[1100], sfxPath[1100], fileName[1100];
	int i, songs = 0, sfx = 0, wavs = 0, presets = 0, err = 0;

	rom = ctx->romData;
	romLen = ctx->romSize;
	if (!FindProject(program->table))
	{
		printf("ERROR: no valid MusyX project at 0x%08lX!\n", (unsigned long)program->table);
		return -1;
	}
	printf("MusyX project 0x%08lX: %d object(s), %d sound effect(s), %d song(s), %d sample(s)\n",
		(unsigned long)program->table, numObjs, numFx, numSongs, numSmps);
	SetEventMap();
	memset(objUsed, 0, sizeof(objUsed));

	evs = NULL;
	numEvs = capEvs = 0;
	for (i = 0; i < numSongs; i++)
	{
		int r;
		snprintf(fileName, sizeof(fileName), "%s/song%d.mid", ctx->outPath, i + 1);
		memset(songPreset, 0, sizeof(songPreset));
		r = ConvertSong(i, fileName);
		if (r > 0)
		{
			songs++;
			if (sf2PerSong)
			{
				char base[32];
				snprintf(base, sizeof(base), "song%d", i + 1);
				if (!WriteSoundFont(ctx->outPath, base, 1, &presets))
					err = 1;
			}
		}
		else if (r < 0)
			err = 1;
	}
	if (numFx > 0)
	{
		snprintf(sfxPath, sizeof(sfxPath), "%s/sfx", ctx->outPath);
		_mkdir(sfxPath);
		for (i = 0; i < numFx; i++)
		{
			int r;
			snprintf(fileName, sizeof(fileName), "%s/sfx%d.mid", sfxPath, i + 1);
			r = ConvertFx(i, fileName);
			if (r > 0)
				sfx++;
			else if (r < 0)
				err = 1;
		}
	}
	free(evs);
	evs = NULL;

	snprintf(samplePath, sizeof(samplePath), "%s/samples", ctx->outPath);
	_mkdir(samplePath);
	for (i = 0; i < numSmps; i++)
	{
		int k, seen = 0;
		for (k = 0; k < i && !seen; k++)
			seen = SmpOfs(k) == SmpOfs(i);
		if (!seen)
			wavs += DumpSample(i, samplePath);
	}

	printf("MusyX: %d song(s), %d sound effect(s), %d sample(s)\n", songs, sfx, wavs);
	/*with -songsf2 this one holds only the sound effects' objects*/
	if (!WriteSoundFont(ctx->outPath, NULL, 0, &presets))
		err = 1;
	return err ? -1 : (songs + sfx > 0);
}
