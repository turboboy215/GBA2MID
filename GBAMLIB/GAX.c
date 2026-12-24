/*GAX (Shin'en)*/
/*Shin'en GAX Sound Engine (v1.99d - 3.05A)

  Songs are found by their structure (no table): GAX 3 songs by their 0xC8-byte header, GAX 2
  (v1.99d - 2.35) songs by their "SoundHandler" graph. Each song becomes an XM module:
    - GAX channels become XM channels, plus up to two control channels for speed, tempo and jumps;
    - every GAX order position becomes one XM pattern (two or more past 256 rows);
    - per-tick slides are rescaled, since GAX slides on every tick of a row and XM skips the first;
    - plain instruments become ordinary XM instruments (sample, volume envelope, auto-vibrato);
    - instruments whose sequence ("perf list") changes the pitch, wave or volume, or that sweep a
      window across their wave, are rendered per note with the engine's own rules (nearest-sample
      resampling at the song's mixing rate) into samples, looped where the output repeats. Their
      volume envelope and vibrato stay native. A legato note jumps into the new note's render at the
      same position (9xx), so the sequence keeps its own speed.
  With -gaxraw every instrument is a plain XM instrument (its sequence's first step) and the
  sequences go to instruments.txt beside the modules.

  Sound effects (the GAX 3 effect bank, or a GAX 2 song whose patterns are all empty) are rendered
  to WAV at the engine's default effect pitch, envelope and vibrato included, looped where they
  repeat. The sample table is saved as it is in samples/.

  Not reproduced: the echo, the song master volume, slides on a row's first tick for speed-1 rows,
  transposition changes under a held note, the envelope loop after a key-off, and a tone portamento
  that is given a new note before it arrives.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "GAX.h"

#define GAX_FRAME_HZ		59.7275
#define GAX_MAX_SONGS		512
#define GAX_MAX_INS			256
#define GAX_SILENT			(-30000)
#define GAX_MAX_RENDER		1792		/*ticks (30 s)*/
#define GAX_FX_TICKS		600			/*sound effects: at most 10 s*/
#define GAX_MAX_RENDERS		8192
#define GAX_XM_BPM			149			/*2.5 * 59.73 Hz*/


static unsigned char* rom;
static unsigned long romLen;
static unsigned long regStart, regEnd;		/*the part's file range*/
static int verMajor, verMinor;
static char verSub;
static int gen;								/*GAX_VER_2/3*/
static int oldIns;							/*old instrument layout (up to 3.0)*/
static int signedPcm;

/*----------------------------------------------------------------------------------------------*/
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

static int S16(unsigned long ofs)
{
	int v = (int)U16(ofs);
	return v >= 32768 ? v - 65536 : v;
}

static int S8(unsigned long ofs)
{
	int v = (int)U8(ofs);
	return v >= 128 ? v - 256 : v;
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

static int IsPtr(unsigned long v)
{
	unsigned long o;
	if (!IsROMPtr(v))
		return 0;
	o = ROMPtrToOfs(v);
	return o < romLen;
}

static unsigned long Off(unsigned long v)
{
	return IsPtr(v) ? ROMPtrToOfs(v) : 0;
}

static void SetEventMap(void)
{
	int i;
	for (i = 0; i < 256; i++)
		EventMap[i] = i < 0x80 ? GAX_EVENT_FULL : i == 0x80 ? GAX_EVENT_EMPTY : i <= 0xF9 ? GAX_EVENT_NOTE :
			i <= 0xFE ? GAX_EVENT_EFFECT : GAX_EVENT_RUN;
	GAX_STEP_SIZE[GAX_EVENT_FULL] = 4;
	GAX_STEP_SIZE[GAX_EVENT_EMPTY] = 1;
	GAX_STEP_SIZE[GAX_EVENT_NOTE] = 2;
	GAX_STEP_SIZE[GAX_EVENT_EFFECT] = 3;
	GAX_STEP_SIZE[GAX_EVENT_RUN] = 2;
}

/*GAX pitch index (1/32 semitone, 0 = 523.25 Hz) -> playback rate in Hz*/
static double PitchHz(long p)
{
	if (p > 0xEF1)
		p = 0xEF1;
	if (p < 0)
		p = 0;
	return 8372.0 * pow(2.0, (p - 1536) / 384.0);
}

/*----------------------------------------------------------------------------------------------
  Version*/
static int FindVersion(void)
{
	static const char key[] = "GAX Sound Engine ";
	unsigned long i, n = (unsigned long)strlen(key);
	for (i = regStart; i + n + 8 < regEnd; i++)
	{
		if (rom[i] == 'G' && memcmp(&rom[i], key, n) == 0)
		{
			const char* p = (const char*)&rom[i + n];
			int a = 0, b = 0;
			if (*p == 'v' || *p == 'V')
				p++;
			if (*p < '0' || *p > '9')
				continue;
			while (*p >= '0' && *p <= '9')
				a = a * 10 + (*p++ - '0');
			if (*p != '.')
				continue;
			p++;
			while (*p >= '0' && *p <= '9')
				b = b * 10 + (*p++ - '0');
			verMajor = a;
			verMinor = b;
			verSub = (char)((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ? (*p | 0x20) : 0);
			return 1;
		}
	}
	return 0;
}

/*----------------------------------------------------------------------------------------------
  Songs*/
typedef struct
{
	unsigned long at;			/*song header (GAX 3) or handler list (GAX 2)*/
	int nch, rows, npat, loop, vol, rate, fxrate;
	unsigned long seq, ins, smp;	/*file offsets*/
	unsigned long chans[32];		/*order tables*/
	char title[64];
	int fxBank;
} GaxSong;

static GaxSong songs[GAX_MAX_SONGS];
static int numSongs;

/*SongInfo at o; nch may be 0 only when zeroOk*/
static int ReadInfo(unsigned long o, GaxSong* s, int zeroOk)
{
	int hasVol = verMajor >= 2 || (verMajor == 1 && verMinor == 99 && verSub >= 'f');
	unsigned long q;
	if (!Ok(o, 0x20))
		return 0;
	memset(s, 0, sizeof(*s));
	s->nch = U16(o);
	s->rows = U16(o + 2);
	s->npat = U16(o + 4);
	s->loop = U16(o + 6);
	q = o + 8;
	s->vol = 0x100;
	if (hasVol)
	{
		s->vol = U16(q);
		q += 4;
	}
	if (!(s->nch >= 1 && s->nch <= 32) && !(zeroOk && s->nch == 0))
		return 0;
	if (s->nch && !(s->rows >= 1 && s->rows <= 0x1FF))
		return 0;
	if (s->nch && !(s->npat >= 1 && s->npat <= 0xFF))
		return 0;
	if (s->nch && s->loop >= s->npat)
		return 0;
	if (s->nch && !IsPtr(U32(q)))
		return 0;
	if (!IsPtr(U32(q + 4)) || !IsPtr(U32(q + 8)))
		return 0;
	s->seq = Off(U32(q));
	s->ins = Off(U32(q + 4));
	s->smp = Off(U32(q + 8));
	q += 12;
	if (verMajor >= 2)
	{
		s->rate = U16(q);
		if (verMajor >= 3)
			s->fxrate = U16(q + 2);
	}
	return 1;
}

/*Decode one pattern: rows of {note, ins, fx, prm} (4 bytes each); returns the end offset*/
static unsigned long DecodePattern(unsigned long o, int rows, unsigned char* out)
{
	unsigned long p = o + 1;
	int r, skip = 0;
	memset(out, 0, (size_t)rows * 4);
	if (U8(o))
		return p;
	for (r = 0; r < rows; r++)
	{
		unsigned int b;
		if (skip)
		{
			skip--;
			continue;
		}
		b = U8(p);
		switch (EventMap[b])
		{
		case GAX_EVENT_RUN:
			skip = (int)((U8(p + 1) - 1) & 0xFF);
			break;
		case GAX_EVENT_EMPTY:
			break;
		case GAX_EVENT_NOTE:
			out[r * 4] = (unsigned char)(b & 0x7F);
			out[r * 4 + 1] = (unsigned char)U8(p + 1);
			break;
		case GAX_EVENT_EFFECT:
			out[r * 4 + 2] = (unsigned char)U8(p + 1);
			out[r * 4 + 3] = (unsigned char)U8(p + 2);
			break;
		default:
			out[r * 4] = (unsigned char)b;
			out[r * 4 + 1] = (unsigned char)U8(p + 1);
			out[r * 4 + 2] = (unsigned char)U8(p + 2);
			out[r * 4 + 3] = (unsigned char)U8(p + 3);
			break;
		}
		p += GAX_STEP_SIZE[EventMap[b]];
	}
	return p;
}

/*Title after the last pattern byte; 1 if every pattern is empty*/
static int SongTitle(GaxSong* s)
{
	unsigned char rows[0x200 * 4];
	unsigned long maxEnd = 0, e;
	int c, o, allEmpty = 1, n = 0;
	for (c = 0; c < s->nch; c++)
		for (o = 0; o < s->npat; o++)
		{
			unsigned long po = s->seq + U16(s->chans[c] + 4UL * o);
			e = DecodePattern(po, s->rows, rows);
			if (!U8(po))
				allEmpty = 0;
			if (e > maxEnd)
				maxEnd = e;
		}
	while (n < 63 && Ok(maxEnd + n, 1) && rom[maxEnd + n] >= 0x20)
	{
		s->title[n] = (char)rom[maxEnd + n];
		n++;
	}
	s->title[n] = '\0';
	return allEmpty;
}

static void FindSongs(void)
{
	unsigned long o;
	numSongs = 0;
	for (o = (regStart + 3) & ~3UL; o + 0xC8 <= regEnd && numSongs < GAX_MAX_SONGS; o += 4)
	{
		GaxSong s;
		int c;
		if (gen == GAX_VER_3)
		{
			unsigned int nch = U16(o);
			if (nch < 1 || nch > 32 || !ReadInfo(o, &s, 0))
				continue;
			if (s.rate > 50000)
				continue;
			for (c = 0; c < 32; c++)
			{
				unsigned long p = U32(o + 0x20 + 4UL * c);
				if (c < s.nch ? !IsPtr(p) : p != 0)
					break;
				if (c < s.nch)
					s.chans[c] = Off(p);
			}
			if (c < 32)
				continue;
			s.at = o;
		}
		else
		{
			unsigned long n = U32(o), mix, info, kids, k;
			if (n < 4 || n > 35 || !IsPtr(U32(o + 4)) || !IsPtr(U32(o + 8)))
				continue;
			for (k = 3; k < n; k++)
				if (!IsPtr(U32(o + 4 + 4 * k)))
					break;
			if (k < n)
				continue;
			mix = Off(U32(o + 4));
			info = Off(U32(o + 8));
			if (!IsPtr(U32(mix)) || !IsPtr(U32(mix + 8)) || !IsPtr(U32(info)) || !IsPtr(U32(info + 8)) ||
				!IsPtr(U32(info + 0x18)))
				continue;
			if (!ReadInfo(Off(U32(info + 0x18)), &s, 0))
				continue;
			if (U32(mix + 0x0C) != (unsigned long)s.nch || !IsPtr(U32(mix + 0x10)))
				continue;
			kids = Off(U32(mix + 0x10));
			for (c = 0; c < s.nch; c++)
			{
				unsigned long h = U32(kids + 4UL * c);
				if (!IsPtr(h) || !IsPtr(U32(Off(h) + 0x18)))
					break;
				s.chans[c] = Off(U32(Off(h) + 0x18));
			}
			if (c < s.nch)
				continue;
			s.at = o;
		}
		s.fxBank = SongTitle(&s);
		songs[numSongs++] = s;
	}
}

/*Effect banks: a SongInfo with no channels and no sequence data (the volume may be set), whose
  instrument 0 is the {1, 0, ...} dummy*/
static int FindFxBanks(GaxSong* banks, int max)
{
	unsigned long o;
	int n = 0, noVol = !(verMajor >= 2 || (verMajor == 1 && verMinor == 99 && verSub >= 'f'));
	for (o = (regStart + 3) & ~3UL; o + 0x20 <= regEnd && n < max; o += 4)
	{
		GaxSong s;
		unsigned long tab, p;
		/*1.99d: no volume field, so the pointers are 4 bytes earlier*/
		unsigned long ip = noVol ? 0x0C : 0x10;
		/*no channels, rows, orders or sequence data; the master volume (2.x+) may be set*/
		if (U32(o) != 0 || U32(o + 4) != 0 || (noVol ? U32(o + 8) : U32(o + 12)) != 0)
			continue;
		if (!IsPtr(U32(o + ip)) || !IsPtr(U32(o + ip + 4)) || !ReadInfo(o, &s, 1))
			continue;
		tab = s.ins;
		if (!IsPtr(U32(tab)) || !IsPtr(U32(tab + 4)))
			continue;
		p = Off(U32(tab));
		if (U8(p) != 1 || U32(p) != 1 || U32(p + 4) != 0)
			continue;
		s.at = o;
		s.fxBank = 1;
		strcpy(s.title, "fx");
		banks[n++] = s;
	}
	return n;
}

/*----------------------------------------------------------------------------------------------
  Instruments*/
typedef struct
{
	int tune, mod, pingpong;
	long start, min, max, modSize, modStep, modSpeed;
} GaxWave;

typedef struct
{
	unsigned long at;
	int ok, blank;
	unsigned char waves[4];
	int vibDelay, vibDepth, vibSpeed;
	unsigned long env;
	int seqSpeed, seqLen;
	unsigned long seq;
	GaxWave wp[4];
} GaxIns;

typedef struct
{
	int note, fixed, wave;
	int cmd[2], prm[2];
} GaxStep;

static void ReadStep(const GaxIns* ins, int k, GaxStep* st)
{
	unsigned long q = ins->seq + 8UL * k;
	int i;
	st->note = (int)U8(q);
	st->fixed = (int)U8(q + 1);
	st->wave = (int)U8(q + 2);
	for (i = 0; i < 2; i++)
	{
		st->prm[i] = (int)U8(q + 4 + 2 * i);
		st->cmd[i] = (int)U8(q + 5 + 2 * i);
	}
}

static int ReadIns(unsigned long tab, int idx, GaxIns* ins)
{
	unsigned long p = U32(tab + 4UL * idx), o, q;
	int i, n;
	memset(ins, 0, sizeof(*ins));
	if (idx <= 0 || idx >= GAX_MAX_INS || !IsPtr(p))
		return 0;
	o = Off(p);
	if (!Ok(o, 0x18))
		return 0;
	ins->at = o;
	ins->blank = U8(o) != 0;
	for (i = 0; i < 4; i++)
		ins->waves[i] = (unsigned char)U8(o + 1 + i);
	ins->vibDelay = (int)U8(o + 8);
	ins->vibDepth = (int)U8(o + 9);
	ins->vibSpeed = (int)U8(o + 10);
	if (oldIns)
	{
		for (i = 0; i < 4; i++)
		{
			q = o + 0x0C + 28UL * i;
			ins->wp[i].mod = (int)U8(q);
			ins->wp[i].pingpong = (int)U8(q + 1);
			ins->wp[i].start = S32(q + 4);
			ins->wp[i].min = S32(q + 8);
			ins->wp[i].max = S32(q + 12);
			ins->wp[i].modSize = S32(q + 16);
			ins->wp[i].modStep = S32(q + 20);
			ins->wp[i].modSpeed = (long)U16(q + 24);
			ins->wp[i].tune = S16(q + 26);
		}
		ins->env = U32(o + 0x7C);
		ins->seqSpeed = (int)U8(o + 0x84);
		ins->seqLen = (int)U8(o + 0x85);
		ins->seq = U32(o + 0x88);
	}
	else
	{
		ins->env = U32(o + 0x0C);
		ins->seqSpeed = (int)U8(o + 0x10);
		ins->seqLen = (int)U8(o + 0x11);
		ins->seq = U32(o + 0x14);
	}
	ins->env = IsPtr(ins->env) ? Off(ins->env) : 0;
	ins->seq = IsPtr(ins->seq) ? Off(ins->seq) : 0;
	if (ins->seq == 0)
		ins->seqLen = 0;
	if (!oldIns)
	{
		n = 1;
		for (i = 0; i < ins->seqLen; i++)
		{
			GaxStep st;
			ReadStep(ins, i, &st);
			if (st.wave > n && st.wave <= 4)
				n = st.wave;
		}
		for (i = 0; i < n; i++)
		{
			q = o + 0x18 + 24UL * i;
			ins->wp[i].tune = S16(q);
			ins->wp[i].mod = (int)U8(q + 2);
			ins->wp[i].pingpong = (int)U8(q + 3);
			ins->wp[i].start = S32(q + 4);
			ins->wp[i].min = S32(q + 8);
			ins->wp[i].max = S32(q + 12);
			ins->wp[i].modSize = S32(q + 16);
			ins->wp[i].modStep = (long)U16(q + 20);
			ins->wp[i].modSpeed = (long)U16(q + 22);
		}
	}
	ins->ok = ins->blank || (ins->env != 0 && Ok(ins->env, 4));
	return ins->ok;
}

/*1.99d starts a plain wave at 0, not at its start offset (only a sweep uses it)*/
static int NoStart(void)
{
	return verMajor < 2;
}

static int SweepWave(const GaxWave* w)
{
	return w->mod && w->min < w->max && w->modSize > 0 && w->modSpeed && w->modStep;
}

/*Does the instrument need its sequence rendered? (0 = a plain sample does it)*/
static int Complex(const GaxIns* ins)
{
	int k, i, wave = 0;
	GaxStep st;
	if (ins->blank || ins->seqLen == 0 || ins->seqSpeed == 0)
		return 0;
	for (k = 0; k < ins->seqLen; k++)
	{
		ReadStep(ins, k, &st);
		if (k == 0)
		{
			wave = st.wave;
			if (st.note == 0)
				return 1;
			if (st.wave && st.wave <= 4 && SweepWave(&ins->wp[st.wave - 1]))
				return 1;
		}
		else if (st.note || (st.wave && st.wave != wave))
			return 1;
		for (i = 0; i < 2; i++)
		{
			int c = st.cmd[i];
			if ((c == 1 || c == 2 || c == 10 || c == 11) && st.prm[i])
				return 1;
			if (c == 12 && k > 0)
				return 1;
			if (c == 5 && k > 0 && st.prm[i] != k)
				return 1;
		}
	}
	return 0;
}

/*Sample table entry*/
static int WaveData(unsigned long smpTab, int idx, unsigned long* data, unsigned long* len)
{
	unsigned long p = U32(smpTab + 8UL * idx), n = U32(smpTab + 8UL * idx + 4);
	if (idx <= 0 || !IsPtr(p) || n == 0 || n > 0x1000000)
		return 0;
	*data = Off(p);
	*len = n;
	if (!Ok(*data, n))
		*len = romLen - *data;
	return *len > 0;
}

static int Pcm(unsigned long ofs)
{
	int v = (int)U8(ofs);
	return signedPcm ? (v >= 128 ? v - 256 : v) : v - 128;
}

/*----------------------------------------------------------------------------------------------
  Instrument renderer (GAXTracker_process_perflist / process_frame / generate_audio)*/
typedef struct
{
	int perfstep, timer, loopCnt, speed;
	long semitone;
	int fixed, slot;
	long pos;
	int dir, waveVol, waveVolSlide, wavePorta;
	int modOn;
	long modPos;
	int modTimer, modDir;
	int envPos, noteOff, vibIdx, vibWait;
} VoiceState;

typedef struct
{
	const GaxIns* ins;
	unsigned long smpTab;
	long base;				/*pattern pitch (1/32 semitone, transpose included)*/
	int spt;				/*output samples per tick*/
	double outRate;
	int bakeEnv, bakeVib;	/*sound effects*/
	VoiceState v;
} Voice;

/*Loop closing: a small per-sample change of the step (Q11) so a loop's phase lines up*/
static double stepCorr, corrAcc;

static const signed char vibTable[64] = {
	0, 12, 25, 37, 49, 60, 71, 81, 90, 98, 106, 112, 117, 122, 125, 126,
	127, 126, 125, 122, 117, 112, 106, 98, 90, 81, 71, 60, 49, 37, 25, 12,
	0, -12, -25, -37, -49, -60, -71, -81, -90, -98, -106, -112, -117, -122, -125, -126,
	-127, -126, -125, -122, -117, -112, -106, -98, -90, -81, -71, -60, -49, -37, -25, -12 };

static void PerfList(Voice* vc)
{
	const GaxIns* ins = vc->ins;
	VoiceState* v = &vc->v;
	GaxStep st;
	int i;
	if (v->perfstep >= ins->seqLen)
	{
		v->speed = 0;
		return;
	}
	ReadStep(ins, v->perfstep, &st);
	v->perfstep++;
	if (st.note)
	{
		v->semitone = (long)(st.note - 2) << 5;
		v->fixed = st.fixed;
		if (st.wave)
		{
			const GaxWave* w;
			v->slot = st.wave - 1;
			if (v->slot > 3)
				v->slot = 3;
			w = &ins->wp[v->slot];
			v->pos = 0;
			v->dir = 1;
			v->waveVol = 255;
			v->modOn = 0;
			if (SweepWave(w))
			{
				v->modOn = 1;
				v->modPos = w->start;
				v->pos = w->start << 11;
				v->modTimer = (int)w->modSpeed;
				v->modDir = 1;
				if (w->start + w->modSize > w->max)
					v->modDir = -1;
			}
			else
				v->pos = NoStart() ? 0 : w->start << 11;
		}
	}
	v->waveVolSlide = 0;
	v->wavePorta = 0;
	for (i = 0; i < 2; i++)
	{
		int prm = st.prm[i];
		switch (st.cmd[i])
		{
		case 1: v->wavePorta = prm; break;
		case 2: v->wavePorta = -prm; break;
		case 5:
			if (v->loopCnt == 0 || --v->loopCnt != 0)
				v->perfstep = prm;
			break;
		case 6:
			if (v->loopCnt == 0)
				v->loopCnt = prm ? prm + 1 : 0;
			break;
		case 10: v->waveVolSlide = prm; break;
		case 11: v->waveVolSlide = -prm; break;
		case 12: v->waveVol = prm; break;
		case 15: v->speed = prm; break;
		}
	}
}

/*Volume envelope at the voice's position (GAXTracker_process_envelope); advances it*/
static int Envelope(Voice* vc)
{
	unsigned long e = vc->ins->env;
	VoiceState* v = &vc->v;
	int cnt = (int)U8(e), sus = (int)U8(e + 1), ls = (int)U8(e + 2), le = (int)U8(e + 3), last, i, t;
	if (e == 0 || cnt == 0)
		return 255;
	t = v->envPos++;
	if (sus != 0xFF && sus < cnt && !v->noteOff && t == (int)U16(e + 4 + 8UL * sus))
		v->envPos = t;
	last = cnt - 1;
	if (t >= (int)U16(e + 4 + 8UL * last))
	{
		if (U8(e + 4 + 8UL * last + 4) == 0 && (le == 0xFF || le < last))
			v->semitone = GAX_SILENT;
		v->envPos = t;
	}
	if (!v->noteOff && ls != 0xFF && le != 0xFF && le < cnt && ls < cnt && t == (int)U16(e + 4 + 8UL * le))
		v->envPos = (int)U16(e + 4 + 8UL * ls);
	for (i = 0; i < last && (int)U16(e + 4 + 8UL * i) < t; i++)
		;
	if (t == (int)U16(e + 4 + 8UL * i) || i == 0)
		return (int)U8(e + 4 + 8UL * i + 4);
	return (((int)S16(e + 4 + 8UL * i + 2) * (t - (int)U16(e + 4 + 8UL * (i - 1)))) >> 8) +
		(int)U8(e + 4 + 8UL * (i - 1) + 4);
}

/*One tick: sequence, frame, then spt samples into out (NULL: skip the audio). Returns the
  number of samples written, 0 once the voice has ended for good.*/
static int VoiceTick(Voice* vc, int16_t* out)
{
	const GaxIns* ins = vc->ins;
	VoiceState* v = &vc->v;
	const GaxWave* w;
	unsigned long data, len;
	int vib = 0, env = 255, i, vol;
	long pitch, step;

	if (v->timer == 0)
	{
		if (v->speed != 0)
		{
			PerfList(vc);
			/*a stopped sequence never runs again: its timer no longer matters*/
			v->timer = v->speed ? v->speed - 1 : 0;
		}
	}
	else
		v->timer = (v->timer - 1) & 0xFF;
	/*frame*/
	if (vc->bakeEnv)
		env = Envelope(vc) & 0xFF;
	if (vc->bakeVib && ins->vibDepth)
	{
		if (v->vibWait <= 0)
			v->vibIdx = (v->vibIdx + ins->vibSpeed) & 63;
		else
			v->vibWait--;
		vib = vibTable[v->vibIdx] * ins->vibDepth >> 8;
	}
	w = &ins->wp[v->slot];
	if (v->modOn && (v->modTimer--, (signed char)v->modTimer <= 0))
	{
		long old = v->modPos;
		v->modTimer = (int)w->modSpeed;
		if (v->modDir > 0)
		{
			v->modPos += w->modStep;
			if (v->modPos + w->modSize > w->max)
			{
				v->modPos -= w->modStep * 2;
				v->modDir = -1;
			}
		}
		else
		{
			v->modPos -= w->modStep;
			if (v->modPos < w->min)
			{
				v->modPos += w->modStep * 2;
				v->modDir = 1;
			}
		}
		v->pos = v->pos - (old << 11) + (v->modPos << 11);
	}
	v->waveVol += v->waveVolSlide;
	if (v->waveVol > 255)
		v->waveVol = 255;
	if (v->waveVol < 0)
		v->waveVol = 0;
	if (v->semitone != GAX_SILENT)
		v->semitone += v->wavePorta;

	/*audio*/
	if (out != NULL)
		memset(out, 0, sizeof(int16_t) * vc->spt);
	if (v->semitone == GAX_SILENT || ins->waves[v->slot] == 0 ||
		!WaveData(vc->smpTab, ins->waves[v->slot], &data, &len))
		return v->speed == 0 && v->timer == 0 ? 0 : vc->spt;
	pitch = v->semitone + vib + (v->fixed ? 0 : vc->base) + w->tune;
	step = (long)(PitchHz(pitch) * 2048.0 / vc->outRate);
	if (step < 1)
		step = 1;
	vol = env * v->waveVol / 255;
	for (i = 0; i < vc->spt; i++)
	{
		long idx = v->pos >> 11, lo, hi;
		int smp;
		if (v->modOn)
		{
			lo = v->modPos;
			hi = v->modPos + w->modSize;
		}
		else if (!w->mod && w->min < w->max)
		{
			lo = w->min;
			hi = w->max;
		}
		else
		{
			lo = -1;
			hi = (long)len;
		}
		if (idx < 0 || idx >= (long)len)
		{
			v->semitone = GAX_SILENT;
			break;
		}
		smp = Pcm(data + idx);
		if (out != NULL)
			out[i] = (int16_t)(smp * vol);
		if (lo >= 0 && w->pingpong && !v->modOn)
		{
			v->pos += step * v->dir;
			if (v->dir > 0 && v->pos >= hi << 11)
			{
				v->pos = (hi << 11) * 2 - v->pos - 1;
				v->dir = -1;
			}
			else if (v->dir < 0 && v->pos < lo << 11)
			{
				v->pos = (lo << 11) * 2 - v->pos;
				v->dir = 1;
			}
		}
		else
		{
			v->pos += step;
			if (stepCorr != 0.0)
			{
				long add;
				corrAcc += stepCorr;
				add = (long)floor(corrAcc);
				corrAcc -= add;
				v->pos += add;
			}
			if (lo >= 0)
			{
				while (v->pos >= hi << 11)
					v->pos -= (hi - lo) << 11;
			}
			else if (v->pos >= (long)len << 11)
			{
				v->semitone = GAX_SILENT;
				i++;
				break;
			}
		}
	}
	return v->semitone == GAX_SILENT && v->speed == 0 && v->timer == 0 ? (i > 0 ? i : 0) : vc->spt;
}

static void VoiceStart(Voice* vc, const GaxIns* ins, unsigned long smpTab, long base, int spt, double rate, int bake)
{
	memset(vc, 0, sizeof(*vc));
	vc->ins = ins;
	vc->smpTab = smpTab;
	vc->base = base;
	vc->spt = spt;
	vc->outRate = rate;
	vc->bakeEnv = vc->bakeVib = bake;
	vc->v.semitone = GAX_SILENT;
	vc->v.dir = 1;
	vc->v.waveVol = 255;
	vc->v.speed = ins->seqSpeed;
	vc->v.vibWait = ins->vibDelay;
}

/*Steady: nothing but a looped wave at a constant pitch and volume from here on*/
static int Steady(const Voice* vc)
{
	const VoiceState* v = &vc->v;
	const GaxWave* w = &vc->ins->wp[v->slot];
	if (v->speed != 0 || v->wavePorta != 0 || v->modOn || v->semitone == GAX_SILENT)
		return 0;
	if (v->waveVolSlide != 0 && !(v->waveVol == 0 || v->waveVol == 255))
		return 0;
	if (w->mod || w->min >= w->max)
		return 0;
	if (vc->bakeVib && vc->ins->vibDepth)
		return 0;
	if (vc->bakeEnv && vc->ins->env)
	{
		unsigned long e = vc->ins->env;
		int cnt = (int)U8(e), sus = (int)U8(e + 1), le = (int)U8(e + 3);
		int lastX = (int)U16(e + 4 + 8UL * (cnt - 1));
		int held = (sus != 0xFF && sus < cnt && v->envPos == (int)U16(e + 4 + 8UL * sus));
		if (!held && !(v->envPos >= lastX && (le == 0xFF || le >= cnt)))
			return 0;
	}
	return 1;
}

typedef struct
{
	int16_t* data;
	long len, loopStart;	/*loopStart -1: one-shot*/
	double rate;
} Rendered;

/*Render a voice for at most maxTicks; loops where the state repeats or the output settles*/
static int RenderVoice(Voice* vc, int maxTicks, Rendered* r)
{
	VoiceState* hist;
	unsigned long* hash;
	int table[8192];
	long cap = (long)(maxTicks + 2) * vc->spt + 65536 + 16, n = 0;
	int t, k;

	r->data = (int16_t*)malloc(sizeof(int16_t) * cap);
	hist = (VoiceState*)malloc(sizeof(VoiceState) * (maxTicks + 1));
	hash = (unsigned long*)malloc(sizeof(unsigned long) * (maxTicks + 1));
	r->loopStart = -1;
	r->rate = vc->outRate;
	if (r->data == NULL || hist == NULL || hash == NULL)
	{
		free(r->data);
		free(hist);
		free(hash);
		r->data = NULL;
		r->len = 0;
		return 0;
	}
	memset(table, 0xFF, sizeof(table));
	for (t = 0; t < maxTicks; t++)
	{
		unsigned long h = 2166136261UL;
		VoiceState key = vc->v;
		const unsigned char* b = (const unsigned char*)&key;
		int got, slot, found = -1;
		/*the same state but for the wave position: a loop if the position is within a sample*/
		key.pos = 0;
		for (k = 0; k < (int)sizeof(VoiceState); k++)
			h = (h ^ b[k]) * 16777619UL;
		for (slot = (int)(h & 8191); table[slot] >= 0 && found < 0; slot = (slot + 1) & 8191)
		{
			VoiceState old = hist[table[slot]];
			long w, d, nS;
			const GaxWave* wv = &vc->ins->wp[vc->v.slot];
			old.pos = 0;
			if (hash[table[slot]] != h || memcmp(&old, &key, sizeof(VoiceState)) != 0)
				continue;
			d = vc->v.pos - hist[table[slot]].pos;
			if (d == 0 || vc->v.semitone == GAX_SILENT)
			{
				found = table[slot];
				stepCorr = 0.0;
				break;
			}
			/*the same but for the phase in the loop: close the loop by bending the step a little*/
			if (vc->v.modOn)
				w = wv->modSize << 11;
			else if (!wv->mod && wv->min < wv->max && !wv->pingpong)
				w = (wv->max - wv->min) << 11;
			else
				continue;
			d %= w;
			if (d > w / 2)
				d -= w;
			if (d < -w / 2)
				d += w;
			nS = (long)(t - table[slot]) * vc->spt;
			{
				long pitch = vc->v.semitone + (vc->v.fixed ? 0 : vc->base) + wv->tune;
				double step = PitchHz(pitch) * 2048.0 / vc->outRate;
				if (fabs((double)d) / nS <= 0.006 * step)
				{
					found = table[slot];
					stepCorr = -(double)d / nS;
				}
			}
		}
		k = found;
		if (found >= 0)
		{
			/*the state at tick t is the state at tick k: render k..t again (with the phase
			  correction) and loop it*/
			int tt;
			long m = (long)k * vc->spt;
			vc->v = hist[k];
			corrAcc = 0.0;
			for (tt = k; tt < t; tt++)
			{
				got = VoiceTick(vc, r->data + m);
				m += got;
				if (got < vc->spt)
					break;
			}
			stepCorr = 0.0;
			if (tt == t)
			{
				n = m;
				r->loopStart = (long)k * vc->spt;
			}
			else
				n = m;
			break;
		}
		while (table[slot] >= 0)
			slot = (slot + 1) & 8191;
		hist[t] = vc->v;
		hash[t] = h;
		table[slot] = t;
		if (t > 0 && Steady(vc))
		{
			/*a looped wave at a fixed step: find a whole number of samples that holds a whole
			  number of its periods*/
			const GaxWave* w = &vc->ins->wp[vc->v.slot];
			long pitch = vc->v.semitone + (vc->v.fixed ? 0 : vc->base) + w->tune;
			long step = (long)(PitchHz(pitch) * 2048.0 / vc->outRate);
			double per = (double)((w->max - w->min) << 11) * (w->pingpong ? 2 : 1) / (step < 1 ? 1 : step);
			double best = 1e9;
			long bestLen = 0, m, want, have;
			if (per > 60000.0)
				goto notSteady;
			for (m = 1; m * per <= 65536.0 || m == 1; m++)
			{
				double err = fabs(m * per - floor(m * per + 0.5));
				if (err < best - 1e-9)
				{
					best = err;
					bestLen = (long)floor(m * per + 0.5);
				}
				if (err < 0.002)
					break;
			}
			if (bestLen < 1)
				bestLen = 1;
			r->loopStart = n;
			want = n + bestLen;
			while (n < want)
			{
				got = VoiceTick(vc, r->data + n);
				have = want - n < got ? want - n : got;
				n += have;
				if (got == 0)
					break;
			}
			n = want <= cap ? want : n;
			break;
		}
	notSteady:
		got = VoiceTick(vc, r->data + n);
		n += got;
		if (got < vc->spt)
			break;
	}
	free(hist);
	free(hash);
	r->len = n;
	if (r->loopStart >= n)
		r->loopStart = -1;
	return n > 0;
}

/*An envelope with no sustain and no loop that ends at 0 silences the note at its last point*/
static int EnvelopeLimit(const GaxIns* g, int ticks)
{
	unsigned long e = g->env;
	int cnt, last;
	if (e == 0 || (cnt = (int)U8(e)) == 0 || U8(e + 1) != 0xFF)
		return ticks;
	if (U8(e + 3) != 0xFF && (int)U8(e + 3) < cnt)
		return ticks;
	if (U8(e + 4 + 8UL * (cnt - 1) + 4) != 0)
		return ticks;
	last = (int)U16(e + 4 + 8UL * (cnt - 1)) + 2;
	return last < ticks ? last : ticks;
}

/*----------------------------------------------------------------------------------------------
  Render cache (music: one per instrument and key; the longest length asked for)*/
typedef struct
{
	unsigned long insAt, smpTab;
	int key;				/*GAX semitone (0 = C-0), transpose included*/
	int need;				/*ticks*/
	int spt;
	double rate;
	Rendered r;
} RenderEntry;

static RenderEntry* renders;
static int numRenders;

static RenderEntry* FindRender(unsigned long insAt, unsigned long smpTab, int key, int spt)
{
	int i;
	for (i = 0; i < numRenders; i++)
		if (renders[i].insAt == insAt && renders[i].smpTab == smpTab && renders[i].key == key && renders[i].spt == spt)
			return &renders[i];
	return NULL;
}

static void NeedRender(unsigned long insAt, unsigned long smpTab, int key, int spt, double rate, int ticks)
{
	RenderEntry* e = FindRender(insAt, smpTab, key, spt);
	if (e == NULL)
	{
		if (numRenders >= GAX_MAX_RENDERS)
			return;
		e = &renders[numRenders++];
		memset(e, 0, sizeof(*e));
		e->insAt = insAt;
		e->smpTab = smpTab;
		e->key = key;
		e->spt = spt;
		e->rate = rate;
	}
	if (ticks > e->need)
		e->need = ticks;
}

/*----------------------------------------------------------------------------------------------
  XM writing*/
typedef struct
{
	unsigned char note, ins, vol, fx, prm;
} XmCell;

typedef struct
{
	int16_t* data;
	long len, loopStart, loopLen;
	int loopType;			/*0 none, 1 forward, 2 ping-pong*/
	int rel, fine;
	char name[23];
} XmSample;

typedef struct
{
	char name[23];
	int numSmp;
	XmSample smp[16];
	unsigned char keymap[96];
	int envPts, envX[12], envY[12], envSus, envLs, envLe, envOn;
	int vibDepth, vibRate, vibSweep;
} XmIns;

/*An original sample, unscaled: written as 8-bit (rendered ones are 16-bit)*/
static int Is8Bit(const XmSample* s)
{
	long k;
	for (k = 0; k < s->len; k++)
		if (s->data[k] & 0xFF)
			return 0;
	return 1;
}

static void PutLE16(FILE* f, unsigned int v)
{
	fputc((int)(v & 0xFF), f);
	fputc((int)((v >> 8) & 0xFF), f);
}

static void PutLE32(FILE* f, unsigned long v)
{
	PutLE16(f, (unsigned int)(v & 0xFFFF));
	PutLE16(f, (unsigned int)(v >> 16));
}

static void PutName(FILE* f, const char* s, int n)
{
	int i, l = (int)strlen(s);
	for (i = 0; i < n; i++)
		fputc(i < l ? s[i] : 0, f);
}

static int WriteXM(const char* path, const char* title, int nch, int numOrd, const unsigned char* ord, int restart,
	int numPat, const int* patRows, XmCell** pats, int numIns, const XmIns* ins)
{
	FILE* f;
	int p, i, s, r, c;
	if ((f = OpenOutFile(path)) == NULL)
		return 0;
	fwrite("Extended Module: ", 1, 17, f);
	PutName(f, title, 20);
	fputc(0x1A, f);
	PutName(f, "GBA2MID", 20);
	PutLE16(f, 0x0104);
	PutLE32(f, 276);
	PutLE16(f, (unsigned int)numOrd);
	PutLE16(f, (unsigned int)restart);
	PutLE16(f, (unsigned int)nch);
	PutLE16(f, (unsigned int)numPat);
	PutLE16(f, (unsigned int)numIns);
	PutLE16(f, 1);					/*linear frequencies*/
	PutLE16(f, 6);
	PutLE16(f, GAX_XM_BPM);
	for (i = 0; i < 256; i++)
		fputc(i < numOrd ? ord[i] : 0, f);
	for (p = 0; p < numPat; p++)
	{
		unsigned char* buf = (unsigned char*)malloc((size_t)patRows[p] * nch * 6 + 1);
		long n = 0;
		if (buf == NULL)
		{
			fclose(f);
			return 0;
		}
		for (r = 0; r < patRows[p]; r++)
			for (c = 0; c < nch; c++)
			{
				const XmCell* x = &pats[p][r * nch + c];
				unsigned char m = 0x80;
				if (x->note) m |= 1;
				if (x->ins) m |= 2;
				if (x->vol) m |= 4;
				if (x->fx) m |= 8;
				if (x->prm) m |= 16;
				buf[n++] = m;
				if (x->note) buf[n++] = x->note;
				if (x->ins) buf[n++] = x->ins;
				if (x->vol) buf[n++] = x->vol;
				if (x->fx) buf[n++] = x->fx;
				if (x->prm) buf[n++] = x->prm;
			}
		PutLE32(f, 9);
		fputc(0, f);
		PutLE16(f, (unsigned int)patRows[p]);
		PutLE16(f, (unsigned int)n);
		fwrite(buf, 1, (size_t)n, f);
		free(buf);
	}
	for (i = 0; i < numIns; i++)
	{
		const XmIns* x = &ins[i];
		PutLE32(f, 263);
		PutName(f, x->name, 22);
		fputc(0, f);
		PutLE16(f, (unsigned int)x->numSmp);
		PutLE32(f, 40);
		fwrite(x->keymap, 1, 96, f);
		for (s = 0; s < 12; s++)
		{
			PutLE16(f, (unsigned int)(s < x->envPts ? x->envX[s] : 0));
			PutLE16(f, (unsigned int)(s < x->envPts ? x->envY[s] : 0));
		}
		for (s = 0; s < 24; s++)
			PutLE16(f, 0);
		fputc(x->envPts, f);
		fputc(0, f);
		fputc(x->envSus >= 0 ? x->envSus : 0, f);
		fputc(x->envLs >= 0 ? x->envLs : 0, f);
		fputc(x->envLe >= 0 ? x->envLe : 0, f);
		fputc(0, f); fputc(0, f); fputc(0, f);
		fputc(x->envOn ? 1 | (x->envSus >= 0 ? 2 : 0) | (x->envLs >= 0 ? 4 : 0) : 0, f);
		fputc(0, f);
		fputc(0, f);					/*sine*/
		fputc(x->vibSweep, f);
		fputc(x->vibDepth, f);
		fputc(x->vibRate, f);
		PutLE16(f, 0);					/*no fadeout*/
		for (s = 0; s < 22; s++)
			fputc(0, f);
		for (s = 0; s < x->numSmp; s++)
		{
			const XmSample* sm = &x->smp[s];
			int w = Is8Bit(sm) ? 1 : 2;
			PutLE32(f, (unsigned long)sm->len * w);
			PutLE32(f, (unsigned long)(sm->loopType ? sm->loopStart * w : 0));
			PutLE32(f, (unsigned long)(sm->loopType ? sm->loopLen * w : 0));
			fputc(64, f);
			fputc(sm->fine & 0xFF, f);
			fputc(sm->loopType | (w == 2 ? 0x10 : 0), f);
			fputc(128, f);
			fputc(sm->rel & 0xFF, f);
			fputc(0, f);
			PutName(f, sm->name, 22);
		}
		for (s = 0; s < x->numSmp; s++)
		{
			const XmSample* sm = &x->smp[s];
			int16_t prev = 0;
			long k;
			int w8 = Is8Bit(sm);
			for (k = 0; k < sm->len; k++)
			{
				if (w8)
					fputc(((sm->data[k] - prev) >> 8) & 0xFF, f);
				else
					PutLE16(f, (unsigned int)(uint16_t)(sm->data[k] - prev));
				prev = sm->data[k];
			}
		}
	}
	i = ferror(f);
	fclose(f);
	return i == 0;
}

/*Relative note and finetune so that XM note xmNote plays a sample at rate Hz*/
static void SetPitch(XmSample* s, double rate, int xmNote)
{
	double semis = 12.0 * log(rate / 8363.0) / log(2.0) - (xmNote - 49);
	int rel = (int)floor(semis + 0.5), fine = (int)floor((semis - rel) * 128.0 + 0.5);
	if (rel < -96) rel = -96;
	if (rel > 95) rel = 95;
	if (fine > 127) fine = 127;
	if (fine < -128) fine = -128;
	s->rel = rel;
	s->fine = fine;
}

/*GAX volume envelope -> XM (12 points at most)*/
static void SetEnvelope(XmIns* x, unsigned long e)
{
	int cnt, sus, ls, le, le0 = -1, i, n, xs[65], ys[65], keep[65];
	x->envOn = 0;
	x->envPts = 0;
	x->envSus = x->envLs = x->envLe = -1;
	if (e == 0 || (cnt = (int)U8(e)) == 0)
		return;
	if (cnt > 64)
		cnt = 64;
	sus = (int)U8(e + 1);
	ls = (int)U8(e + 2);
	le = (int)U8(e + 3);
	for (i = 0; i < cnt; i++)
	{
		xs[i] = (int)U16(e + 4 + 8UL * i);
		ys[i] = ((int)U8(e + 4 + 8UL * i + 4) * 64 + 127) / 255;
		keep[i] = 1;
	}
	/*GAX plays the loop end tick and then jumps (a cycle of end - start + 1 ticks); XM jumps on
	  reaching the end tick (end - start). One more point, holding the end's value, makes up the tick.*/
	if (ls != 0xFF && le != 0xFF && ls < cnt && le < cnt && ls <= le)
	{
		for (i = cnt; i > le + 1; i--)
		{
			xs[i] = xs[i - 1];
			ys[i] = ys[i - 1];
			keep[i] = 1;
		}
		xs[le + 1] = xs[le] + 1;
		ys[le + 1] = ys[le];
		keep[le + 1] = 1;
		cnt++;
		if (sus != 0xFF && sus > le && sus < cnt)
			sus++;
		le0 = le;
		le++;
	}
	/*drop the interior points that matter least*/
	n = cnt;
	while (n > 12)
	{
		int best = -1, a, b;
		double bestErr = 1e18;
		for (i = 1; i < cnt - 1; i++)
		{
			double err;
			if (!keep[i] || i == sus || i == ls || i == le || i == le0)
				continue;
			for (a = i - 1; !keep[a]; a--)
				;
			for (b = i + 1; !keep[b]; b++)
				;
			err = fabs(ys[a] + (double)(ys[b] - ys[a]) * (xs[i] - xs[a]) / (xs[b] > xs[a] ? xs[b] - xs[a] : 1) - ys[i]);
			if (err < bestErr)
			{
				bestErr = err;
				best = i;
			}
		}
		if (best < 0)
			break;
		keep[best] = 0;
		n--;
	}
	for (i = 0; i < cnt && x->envPts < 12; i++)
	{
		if (!keep[i])
			continue;
		if (x->envPts > 0 && xs[i] <= x->envX[x->envPts - 1])
			xs[i] = x->envX[x->envPts - 1] + 1;
		if (i == sus) x->envSus = x->envPts;
		if (i == ls && le != 0xFF && le < cnt) x->envLs = x->envPts;
		if (i == le && ls != 0xFF && ls < cnt) x->envLe = x->envPts;
		x->envX[x->envPts] = xs[i];
		x->envY[x->envPts] = ys[i];
		x->envPts++;
	}
	if (x->envLs < 0 || x->envLe < 0 || x->envLe < x->envLs)
		x->envLs = x->envLe = -1;
	if (x->envPts == 1)
	{
		x->envX[1] = x->envX[0] + 1;
		x->envY[1] = x->envY[0];
		x->envPts = 2;
	}
	x->envOn = 1;
}

static void SetVibrato(XmIns* x, const GaxIns* g)
{
	int d = (g->vibDepth + 2) / 4;
	if (g->vibDepth == 0)
		return;
	x->vibDepth = d < 1 ? 1 : d > 15 ? 15 : d;
	x->vibRate = g->vibSpeed * 4 > 63 ? 63 : g->vibSpeed * 4;
	x->vibSweep = g->vibDelay > 255 ? 255 : g->vibDelay;
}

/*A plain instrument as an XM sample (the sequence step it settles on). Fixed-pitch ones play at C-4.*/
static int NativeSample(const GaxIns* g, unsigned long smpTab, XmSample* s, int* fixed)
{
	GaxStep st;
	const GaxWave* w;
	unsigned long data, len;
	long from, to, k;
	int slot = 0, vol = 255, i, note = 2;
	double semis;

	memset(s, 0, sizeof(*s));
	*fixed = 0;
	/*the step the sequence settles on: the last one with a note, unless it loops*/
	if (g->seqLen > 0)
	{
		int k, use = 0, loops = 0;
		for (k = 0; k < g->seqLen; k++)
		{
			ReadStep(g, k, &st);
			if (st.cmd[0] == 5 || st.cmd[1] == 5)
				loops = 1;
			if (st.note)
				use = k;
		}
		if (loops)
			use = 0;
		ReadStep(g, use, &st);
		if (st.note)
			note = st.note;
		*fixed = st.fixed;
		if (st.wave >= 1 && st.wave <= 4)
			slot = st.wave - 1;
		else
		{
			/*keeps the wave of an earlier step*/
			for (k = use - 1; k >= 0; k--)
			{
				GaxStep e;
				ReadStep(g, k, &e);
				if (e.note && e.wave >= 1 && e.wave <= 4)
				{
					slot = e.wave - 1;
					break;
				}
			}
		}
		for (k = 0; k <= use; k++)
		{
			GaxStep e;
			ReadStep(g, k, &e);
			if (e.note && e.wave)
				vol = 255;
			for (i = 0; i < 2; i++)
				if (e.cmd[i] == 12)
					vol = e.prm[i];
		}
	}
	w = &g->wp[slot];
	if (g->waves[slot] == 0 || !WaveData(smpTab, g->waves[slot], &data, &len))
		return 0;
	from = w->start > 0 && w->start < (long)len && !SweepWave(w) && NoStart() ? 0 :
		w->start > 0 && w->start < (long)len ? w->start : 0;
	to = (long)len;
	if (SweepWave(w))
	{
		/*the window it starts with, as a static loop*/
		s->loopType = 1;
		to = w->start + w->modSize <= (long)len ? w->start + w->modSize : (long)len;
		s->loopStart = 0;
		s->loopLen = to - from;
	}
	else if (!w->mod && w->min < w->max && w->max <= (long)len)
	{
		if (from > w->min)
			from = w->min;
		to = w->max;
		s->loopType = w->pingpong ? 2 : 1;
		s->loopStart = w->min - from;
		s->loopLen = w->max - w->min;
	}
	s->len = to - from;
	if (s->len <= 0)
		return 0;
	s->data = (int16_t*)malloc(sizeof(int16_t) * s->len);
	if (s->data == NULL)
		return 0;
	for (k = 0; k < s->len; k++)
		s->data[k] = (int16_t)(Pcm(data + from + k) * 256 * vol / 255);
	/*GAX pitch = (note - 2) * 32 + tune [+ pattern note]; XM note n = GAX note n + 1*/
	semis = (note - 2) + w->tune / 32.0 + 12.0 * log(8372.0 / 8363.0) / log(2.0);
	if (*fixed)
		semis -= 48;
	s->rel = (int)floor(semis + 0.5);
	s->fine = (int)floor((semis - s->rel) * 128.0 + 0.5);
	if (s->fine > 127) s->fine = 127;
	return 1;
}

/*----------------------------------------------------------------------------------------------
  Song walk*/
#define CH_SPEED	0
#define CH_TEMPO	1

typedef struct
{
	int gIns;				/*GAX instrument playing, 0 none*/
	int complexIns, fixedIns, susEnv;
	long pitch;				/*cur_pitch, 1/32 semitone, no transpose*/
	long lerp, target;		/*tone portamento*/
	int key;				/*render key at the last trigger (GAX semitone, transpose included)*/
	long chainStart;		/*tick of the last instrument trigger*/
	int chainKeys[16], numChain;
	int xmIns, xmNote;
} ChanState;

typedef struct
{
	int used;				/*0 unused, 1 native, 2 rendered*/
	int xmIns;				/*native: its XM instrument*/
	int fixed;
} InsUse;

/*per song: XM instrument of each rendered key*/
typedef struct
{
	int gIns, key, xmIns, smp;
} KeyMap;

static GaxIns insCache[GAX_MAX_INS];
static int insCached[GAX_MAX_INS];
static unsigned long insCacheTab;

static const GaxIns* Ins(unsigned long tab, int idx)
{
	if (idx <= 0 || idx >= GAX_MAX_INS)
		return NULL;
	if (tab != insCacheTab)
	{
		memset(insCached, 0, sizeof(insCached));
		insCacheTab = tab;
	}
	if (!insCached[idx])
	{
		ReadIns(tab, idx, &insCache[idx]);
		insCached[idx] = 1;
	}
	return insCache[idx].ok && !insCache[idx].blank ? &insCache[idx] : NULL;
}

static int SongSpt(const GaxSong* s)
{
	int rate = s->rate ? s->rate : 15769, spt = (int)floor(rate / GAX_FRAME_HZ + 0.5);
	return spt < 64 ? 64 : spt;
}

static void EndChain(ChanState* c, const GaxSong* s, long now, int spt)
{
	int k;
	const GaxIns* g;
	if (c->gIns && c->complexIns && (g = Ins(s->ins, c->gIns)) != NULL)
	{
		long len = now - c->chainStart + 2;
		if (len > GAX_MAX_RENDER)
			len = GAX_MAX_RENDER;
		for (k = 0; k < c->numChain; k++)
			NeedRender(g->at, s->smp, c->chainKeys[k], spt, spt * GAX_FRAME_HZ, (int)len);
	}
	c->numChain = 0;
}

static void AddChainKey(ChanState* c, int key)
{
	int k;
	for (k = 0; k < c->numChain; k++)
		if (c->chainKeys[k] == key)
			return;
	if (c->numChain < 16)
		c->chainKeys[c->numChain++] = key;
}

static unsigned char* stepBuf;		/*[ch][order][row][4]*/

static unsigned char* Step(const GaxSong* s, int c, int o, int r)
{
	return stepBuf + (((size_t)c * s->npat + o) * s->rows + r) * 4;
}

static int VolCol(int v)
{
	return 0x10 + (v * 64 + 127) / 255;
}

/*mode 0: collect renders; mode 1: fill XM patterns. Returns the XM rows written.*/
static int WalkSong(const GaxSong* s, int mode, InsUse* use, const KeyMap* km, int numKm,
	XmCell** pats, int* patRows, unsigned char* ord, int* numOrd, int* restart, int ctrl)
{
	ChanState ch[32];
	int o, r, c, speedLo = 6, speedHi = 0, lastTicks = 6, lastBpm = GAX_XM_BPM, stop = 0;
	int spt = SongSpt(s), nchX = s->nch + ctrl, xmOrd = 0, firstOrd[256];
	long T = 0;
	memset(ch, 0, sizeof(ch));

	/*XM order positions of each GAX order*/
	for (o = 0; o < s->npat; o++)
	{
		firstOrd[o] = xmOrd;
		xmOrd += (s->rows + 255) / 256;
	}
	if (mode == 1)
	{
		*numOrd = xmOrd > 256 ? 256 : xmOrd;
		for (o = 0; o < *numOrd; o++)
			ord[o] = (unsigned char)o;
		*restart = firstOrd[s->loop] < 256 ? firstOrd[s->loop] : 0;
	}

	for (o = 0; o < s->npat && !stop; o++)
	{
		int brk = 0;
		for (r = 0; r < s->rows && !brk && !stop; r++)
		{
			int ticks, x = firstOrd[o] + r / 256, xr = r % 256;
			XmCell* row = mode == 1 && x < 256 ? pats[x] + (size_t)xr * nchX : NULL;
			/*row speed: effects first*/
			for (c = 0; c < s->nch; c++)
			{
				unsigned char* st = Step(s, c, o, r);
				if (st[2] == GAX_FX_SPEED)
				{
					if (st[3] == 0)
						stop = 1;
					else
					{
						speedLo = st[3];
						speedHi = 0;
					}
				}
				else if (st[2] == GAX_FX_SPEED2 && st[3])
				{
					speedLo = st[3] >> 4;
					speedHi = st[3] & 15;
					if (speedLo == 0)
					{
						speedLo = speedHi;
						speedHi = 0;
					}
				}
				else if (st[2] == GAX_FX_BREAK)
					brk = 1;
			}
			ticks = speedLo;
			if (stop)
				break;
			if (row != NULL && ctrl)
			{
				int d = (ticks + 30) / 31, sp = (ticks + d / 2) / d, bpm = (int)floor(GAX_XM_BPM / (double)d + 0.5);
				if (ticks != lastTicks)
				{
					row[s->nch + CH_SPEED].fx = 0x0F;
					row[s->nch + CH_SPEED].prm = (unsigned char)sp;
				}
				if (ctrl > 1 && bpm != lastBpm)
				{
					row[s->nch + CH_TEMPO].fx = 0x0F;
					row[s->nch + CH_TEMPO].prm = (unsigned char)bpm;
				}
				lastBpm = bpm;
				if (brk && o + 1 < s->npat)
				{
					/*the next GAX order starts at row 0*/
					if (ctrl > 1 && !row[s->nch + CH_TEMPO].fx)
					{
						row[s->nch + CH_TEMPO].fx = 0x0B;
						row[s->nch + CH_TEMPO].prm = (unsigned char)(firstOrd[o + 1] < 256 ? firstOrd[o + 1] : 0);
					}
					else if (!row[s->nch + CH_SPEED].fx)
					{
						row[s->nch + CH_SPEED].fx = 0x0B;
						row[s->nch + CH_SPEED].prm = (unsigned char)(firstOrd[o + 1] < 256 ? firstOrd[o + 1] : 0);
					}
				}
			}
			lastTicks = ticks;

			for (c = 0; c < s->nch; c++)
			{
				unsigned char* st = Step(s, c, o, r);
				int note = st[0], gi = st[1], fx = st[2], prm = st[3];
				int tr = S8(s->chans[c] + 4UL * o + 2);
				ChanState* cs = &ch[c];
				XmCell* cell = row != NULL ? &row[c] : NULL;
				const GaxIns* g;
				int delay = 0;

				if (fx == GAX_FX_EXT && (prm >> 4) == 13)
				{
					delay = prm & 15;
					if (cell)
					{
						cell->fx = 0x0E;
						cell->prm = (unsigned char)(0xD0 | delay);
					}
				}
				/*volume column*/
				if (cell)
				{
					if (fx == GAX_FX_VOLUME)
						cell->vol = (unsigned char)VolCol(prm);
					else if ((fx == GAX_FX_VOL_UP || fx == GAX_FX_VOL_DOWN) && prm)
					{
						int v;
						if (ticks > 1)
						{
							v = (int)floor(prm * 64.0 * ticks / (255.0 * (ticks - 1)) + 0.5);
							v = v < 1 ? 1 : v > 15 ? 15 : v;
							cell->vol = (unsigned char)((fx == GAX_FX_VOL_UP ? 0x70 : 0x60) + v);
						}
						else
						{
							v = (int)floor(prm * 64.0 / 255.0 + 0.5);
							v = v < 1 ? 1 : v > 15 ? 15 : v;
							cell->vol = (unsigned char)((fx == GAX_FX_VOL_UP ? 0x90 : 0x80) + v);
						}
					}
				}

				if (fx == GAX_FX_TONE_PORTA && note >= 2)
				{
					long tgt = (long)(note - 2) << 5;
					if (prm)
					{
						cs->target = tgt;
						cs->lerp = (tgt - cs->pitch) / prm;
					}
					if (gi)
					{
						/*the instrument restarts, but the pitch keeps sliding*/
						g = Ins(s->ins, gi);
						cs->gIns = g ? gi : 0;
					}
					if (cell && cs->gIns && !cs->fixedIns && cs->lerp)
					{
						long dist = labs(tgt - cs->pitch);
						int rate = ticks > 1 ? (int)ceil(dist * (double)ticks / (2.0 * prm * (ticks - 1))) : 255;
						cell->note = (unsigned char)(note - 1 + tr < 1 ? 1 : note - 1 + tr > 96 ? 96 : note - 1 + tr);
						if (gi)
							cell->ins = (unsigned char)cs->xmIns;
						cell->fx = 0x03;
						cell->prm = (unsigned char)(rate < 1 ? 1 : rate > 255 ? 255 : rate);
					}
				}
				else if (note == 1)
				{
					if (cs->gIns && !cs->susEnv)
					{
						if (mode == 0)
							EndChain(cs, s, T, spt);
						cs->gIns = 0;
						if (cell)
						{
							if (!cell->vol)
								cell->vol = 0x10;
							else
								cell->note = 97;
						}
					}
					else if (cell && cs->gIns)
						cell->note = 97;
					cs->lerp = 0;
				}
				else if (note >= 2 || gi)
				{
					int legato = gi == 0;
					if (note >= 2)
						cs->pitch = (long)(note - 2) << 5;
					if (gi)
					{
						g = Ins(s->ins, gi);
						if (mode == 0)
							EndChain(cs, s, T, spt);
						cs->lerp = 0;
						cs->gIns = g ? gi : 0;
						cs->chainStart = T + delay;
						if (g)
						{
							cs->complexIns = !gaxRaw && Complex(g);
							{
								GaxStep st0;
								cs->fixedIns = 0;
								if (g->seqLen)
								{
									ReadStep(g, 0, &st0);
									cs->fixedIns = cs->complexIns ? st0.fixed : use[gi].fixed;
								}
							}
							cs->susEnv = g->env && U8(g->env + 1) != 0xFF;
							if (use[gi].used == 0)
								use[gi].used = cs->complexIns ? 2 : 1;
						}
						else if (cell)
						{
							/*blank instrument: silence*/
							if (!cell->vol)
								cell->vol = 0x10;
						}
					}
					if (cs->gIns && (g = Ins(s->ins, cs->gIns)) != NULL)
					{
						int key = (int)(cs->pitch >> 5) + tr;
						if (cs->complexIns)
						{
							int k, xi = 0, xn = key + 1;
							if (mode == 0)
								AddChainKey(cs, key);
							for (k = 0; k < numKm; k++)
								if (km[k].gIns == cs->gIns && km[k].key == key)
									xi = km[k].xmIns;
							if (cell && xi)
							{
								cell->note = (unsigned char)(xn < 1 ? 1 : xn > 96 ? 96 : xn);
								if (!legato || xi != cs->xmIns)
									cell->ins = (unsigned char)xi;
								if (legato && !cell->fx)
								{
									/*jump into the new render where the old one was*/
									RenderEntry* e = FindRender(g->at, s->smp, key, spt);
									long pos = (T - cs->chainStart) * (long)spt;
									if (e && e->r.loopStart >= 0 && pos >= e->r.len)
										pos = e->r.loopStart + (pos - e->r.loopStart) % (e->r.len - e->r.loopStart);
									if (pos / 256 > 0 && pos / 256 <= 255)
									{
										cell->fx = 0x09;
										cell->prm = (unsigned char)(pos / 256);
									}
								}
								cs->xmIns = xi;
							}
						}
						else if (cell)
						{
							if (cs->fixedIns)
							{
								if (!legato)
								{
									cell->note = 49;
									cell->ins = (unsigned char)use[cs->gIns].xmIns;
								}
							}
							else
							{
								int xn = key + 1;
								cell->note = (unsigned char)(xn < 1 ? 1 : xn > 96 ? 96 : xn);
								if (!legato)
									cell->ins = (unsigned char)use[cs->gIns].xmIns;
								else if (!cell->fx)
								{
									cell->fx = 0x03;
									cell->prm = 0xFF;
								}
							}
							cs->xmIns = use[cs->gIns].xmIns;
						}
						cs->key = key;
					}
				}
				else if (cs->lerp && cell && !cell->fx && cs->gIns && !cs->fixedIns)
				{
					cell->fx = 0x03;
					cell->prm = 0;
				}

				/*pitch slides*/
				if (fx == GAX_FX_PORTA_UP || fx == GAX_FX_PORTA_DOWN)
				{
					cs->pitch += (fx == GAX_FX_PORTA_UP ? prm : -prm) * (long)ticks;
					if (cell && !cell->fx && prm && cs->gIns && !cs->fixedIns)
					{
						if (ticks > 1)
						{
							int v = (int)floor(prm * (double)ticks / (2.0 * (ticks - 1)) + 0.5);
							cell->fx = (unsigned char)(fx == GAX_FX_PORTA_UP ? 1 : 2);
							cell->prm = (unsigned char)(v < 1 ? 1 : v > 255 ? 255 : v);
						}
						else
						{
							int v = (prm + 1) / 2;
							cell->fx = 0x0E;
							cell->prm = (unsigned char)((fx == GAX_FX_PORTA_UP ? 0x10 : 0x20) | (v > 15 ? 15 : v < 1 ? 1 : v));
						}
					}
				}
				if (cs->lerp)
				{
					long before = cs->target - cs->pitch;
					cs->pitch += cs->lerp * ticks;
					if ((before < 0) != (cs->target - cs->pitch < 0) || cs->target == cs->pitch)
					{
						cs->pitch = cs->target;
						cs->lerp = 0;
					}
				}
			}
			T += ticks;
			if (speedHi)
			{
				int t = speedLo;
				speedLo = speedHi;
				speedHi = t;
			}
		}
	}
	if (mode == 0)
		for (c = 0; c < s->nch; c++)
			EndChain(&ch[c], s, T + 600, spt);
	return xmOrd;
}

/*----------------------------------------------------------------------------------------------*/
static void SafeName(char* dst, size_t size, const char* src)
{
	size_t i, n = 0;
	for (i = 0; src[i] && n + 1 < size; i++)
	{
		char ch = src[i];
		if (ch == '"' || ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '<' || ch == '>' || ch == '|')
			continue;
		if ((unsigned char)ch < 0x20 || (unsigned char)ch >= 0x7F)
			continue;
		dst[n++] = ch;
	}
	while (n > 0 && dst[n - 1] == ' ')
		n--;
	dst[n] = '\0';
}

/*The quoted name of a song title ("name" (c) artist)*/
static void SongName(const GaxSong* s, char* out, size_t size)
{
	const char* a = strchr(s->title, '"');
	const char* b = a ? strchr(a + 1, '"') : NULL;
	char tmp[64];
	if (a && b && b > a + 1)
	{
		size_t n = (size_t)(b - a - 1) < sizeof(tmp) - 1 ? (size_t)(b - a - 1) : sizeof(tmp) - 1;
		memcpy(tmp, a + 1, n);
		tmp[n] = '\0';
	}
	else
		snprintf(tmp, sizeof(tmp), "%s", s->title);
	SafeName(out, size, tmp);
}

static void DumpSequences(FILE* f, const GaxSong* s, const InsUse* use)
{
	int i, k;
	fprintf(f, "Song \"%s\"\n", s->title);
	for (i = 1; i < GAX_MAX_INS; i++)
	{
		const GaxIns* g;
		GaxStep st;
		if (!use[i].used || (g = Ins(s->ins, i)) == NULL)
			continue;
		fprintf(f, "  Instrument %02X (XM %d): waves %d %d %d %d, vibrato delay %d depth %d speed %d, sequence speed %d\n",
			i, use[i].xmIns, g->waves[0], g->waves[1], g->waves[2], g->waves[3], g->vibDelay, g->vibDepth, g->vibSpeed, g->seqSpeed);
		for (k = 0; k < g->seqLen; k++)
		{
			ReadStep(g, k, &st);
			fprintf(f, "    %02d: note %3d%s wave %d  %X%02X %X%02X\n", k, st.note, st.fixed ? " fixed" : "      ", st.wave,
				st.cmd[0], st.prm[0], st.cmd[1], st.prm[1]);
		}
		for (k = 0; k < 4; k++)
		{
			const GaxWave* w = &g->wp[k];
			if (g->waves[k])
				fprintf(f, "    wave %d: tune %d start %ld loop %ld-%ld%s%s, sweep size %ld step %ld speed %ld\n", k + 1, w->tune,
					w->start, w->min, w->max, w->pingpong ? " ping-pong" : "", w->mod ? " (sweep)" : "", w->modSize, w->modStep, w->modSpeed);
		}
	}
	fprintf(f, "\n");
}

static int ConvertSong(const GaxSong* s, int idx, const char* outPath, FILE* seqTxt)
{
	InsUse use[GAX_MAX_INS];
	KeyMap* km = NULL;
	XmIns* xins = NULL;
	XmCell* pats[256];
	int patRows[256], numPat, numOrd = 0, restart = 0, numXm = 0, numKm = 0, i, k, ctrl, ok = 0;
	unsigned char ord[256];
	char name[80], path[1200];
	int spt = SongSpt(s);
	size_t o, r, c;

	memset(use, 0, sizeof(use));
	/*walk once to find the instruments and keys*/
	WalkSong(s, 0, use, NULL, 0, NULL, NULL, NULL, NULL, NULL, 0);

	/*XM instruments: plain ones, then the rendered keys in groups of 16*/
	km = (KeyMap*)calloc(GAX_MAX_RENDERS, sizeof(KeyMap));
	xins = (XmIns*)calloc(128, sizeof(XmIns));
	if (km == NULL || xins == NULL)
		goto done;
	for (i = 1; i < GAX_MAX_INS && numXm < 128; i++)
	{
		const GaxIns* g = Ins(s->ins, i);
		XmIns* x;
		int fixed;
		if (use[i].used != 1 || g == NULL)
			continue;
		x = &xins[numXm];
		snprintf(x->name, sizeof(x->name), "Ins %02X", i);
		if (NativeSample(g, s->smp, &x->smp[0], &fixed))
		{
			snprintf(x->smp[0].name, sizeof(x->smp[0].name), "Ins %02X", i);
			x->numSmp = 1;
		}
		SetEnvelope(x, g->env);
		SetVibrato(x, g);
		use[i].xmIns = ++numXm;
		use[i].fixed = fixed;
	}
	for (i = 1; i < GAX_MAX_INS; i++)
	{
		const GaxIns* g = Ins(s->ins, i);
		int keys[128], nk = 0;
		if (use[i].used != 2 || g == NULL)
			continue;
		for (k = 0; k < numRenders; k++)
			if (renders[k].insAt == g->at && renders[k].smpTab == s->smp && renders[k].spt == spt && nk < 128 &&
				renders[k].r.data != NULL)
				keys[nk++] = k;
		/*sort by key*/
		for (k = 1; k < nk; k++)
		{
			int t = keys[k], j = k;
			while (j > 0 && renders[keys[j - 1]].key > renders[t].key)
			{
				keys[j] = keys[j - 1];
				j--;
			}
			keys[j] = t;
		}
		for (k = 0; k < nk && numXm < 128; k += 16)
		{
			XmIns* x = &xins[numXm];
			int j, n = nk - k < 16 ? nk - k : 16, key;
			snprintf(x->name, sizeof(x->name), "Ins %02X (rendered)", i);
			for (j = 0; j < n; j++)
			{
				RenderEntry* e = &renders[keys[k + j]];
				XmSample* sm = &x->smp[j];
				int xn = e->key + 1;
				sm->data = e->r.data;
				sm->len = e->r.len;
				if (e->r.loopStart >= 0)
				{
					sm->loopType = 1;
					sm->loopStart = e->r.loopStart;
					sm->loopLen = e->r.len - e->r.loopStart;
				}
				if (xn < 1) xn = 1;
				if (xn > 96) xn = 96;
				SetPitch(sm, e->r.rate, xn);
				snprintf(sm->name, sizeof(sm->name), "Ins %02X key %d", i, e->key);
				km[numKm].gIns = i;
				km[numKm].key = e->key;
				km[numKm].xmIns = numXm + 1;
				km[numKm].smp = j;
				numKm++;
			}
			x->numSmp = n;
			/*every key plays the nearest render*/
			for (key = 0; key < 96; key++)
			{
				int best = 0, bd = 1000;
				for (j = 0; j < n; j++)
				{
					int xn = renders[keys[k + j]].key + 1, d;
					if (xn < 1) xn = 1;
					if (xn > 96) xn = 96;
					d = abs(xn - 1 - key);
					if (d < bd)
					{
						bd = d;
						best = j;
					}
				}
				x->keymap[key] = (unsigned char)best;
			}
			SetEnvelope(x, g->env);
			SetVibrato(x, g);
			numXm++;
		}
	}

	ctrl = s->nch <= 30 ? 2 : s->nch == 31 ? 1 : 0;
	numPat = 0;
	for (o = 0; o < (size_t)s->npat; o++)
		for (r = 0; r < (size_t)s->rows; r += 256)
		{
			if (numPat >= 256)
				break;
			patRows[numPat] = s->rows - (int)r < 256 ? s->rows - (int)r : 256;
			pats[numPat] = (XmCell*)calloc((size_t)patRows[numPat] * (s->nch + ctrl), sizeof(XmCell));
			if (pats[numPat] == NULL)
				goto done;
			numPat++;
		}
	WalkSong(s, 1, use, km, numKm, pats, patRows, ord, &numOrd, &restart, ctrl);

	SongName(s, name, sizeof(name));
	snprintf(path, sizeof(path), "%s/song%02d%s%s.xm", outPath, idx, name[0] ? " " : "", name);
	ok = WriteXM(path, name, s->nch + ctrl, numOrd, ord, restart, numPat, patRows, pats, numXm, xins);
	if (seqTxt != NULL)
		DumpSequences(seqTxt, s, use);
	(void)c;
	for (i = 0; i < numPat; i++)
		free(pats[i]);
done:
	if (xins != NULL)
	{
		/*rendered sample data belongs to the cache*/
		for (i = 0; i < numXm; i++)
			if (strstr(xins[i].name, "rendered") == NULL)
				for (k = 0; k < xins[i].numSmp; k++)
					free(xins[i].smp[k].data);
	}
	free(xins);
	free(km);
	return ok;
}

/*Decode every pattern of a song into stepBuf*/
static int LoadSteps(const GaxSong* s)
{
	int c, o;
	free(stepBuf);
	stepBuf = (unsigned char*)calloc((size_t)s->nch * s->npat * s->rows * 4 + 4, 1);
	if (stepBuf == NULL)
		return 0;
	for (c = 0; c < s->nch; c++)
		for (o = 0; o < s->npat; o++)
			DecodePattern(s->seq + U16(s->chans[c] + 4UL * o), s->rows, Step(s, c, o, 0));
	return 1;
}

static int RenderFx(unsigned long tab, unsigned long smpTab, int rate, const char* dir)
{
	int i, n = 0;
	int spt = (int)floor((rate ? rate : 15769) / GAX_FRAME_HZ + 0.5);
	char path[1200];
	_mkdir(dir);
	for (i = 1; i < GAX_MAX_INS; i++)
	{
		GaxIns g;
		Voice vc;
		Rendered r;
		if (!IsPtr(U32(tab + 4UL * i)))
			break;
		if (!ReadIns(tab, i, &g))
			break;
		if (g.blank)
			continue;
		VoiceStart(&vc, &g, smpTab, (8 - 2) << 5, spt, spt * GAX_FRAME_HZ, 1);
		if (RenderVoice(&vc, GAX_FX_TICKS, &r) && r.len > 0)
		{
			int16_t* d = r.data;
			long k, peak = 0;
			for (k = 0; k < r.len; k++)
				if (labs(d[k]) > peak)
					peak = labs(d[k]);
			if (peak > 0)
			{
				snprintf(path, sizeof(path), "%s/fx%03d.wav", dir, i);
				n += WriteWAV16(path, d, (unsigned long)r.len, (unsigned long)floor(r.rate + 0.5), r.loopStart >= 0,
					(unsigned long)(r.loopStart >= 0 ? r.loopStart : 0), (unsigned long)(r.len - 1));
			}
		}
		free(r.data);
	}
	return n;
}

static int DumpSamples(unsigned long smpTab, const char* dir)
{
	int i, n = 0, zeros = 0;
	char path[1200];
	_mkdir(dir);
	for (i = 1; i < 4096; i++)
	{
		unsigned long data, len, k;
		unsigned char* buf;
		unsigned long p = U32(smpTab + 8UL * i), l = U32(smpTab + 8UL * i + 4);
		/*unused slots are {0, 0}; the table ends at the first entry that is not a sample*/
		if (p == 0 && l == 0)
		{
			if (++zeros > 256)
				break;
			continue;
		}
		zeros = 0;
		if (!IsPtr(p) || l == 0 || l > 0x400000)
			break;
		if (!WaveData(smpTab, i, &data, &len))
			continue;
		buf = (unsigned char*)malloc(len);
		if (buf == NULL)
			continue;
		for (k = 0; k < len; k++)
			buf[k] = (unsigned char)(Pcm(data + k) + 128);
		snprintf(path, sizeof(path), "%s/sample%03d.wav", dir, i);
		n += WriteWAV8(path, buf, len, 8372, 0, 0, 0);
		free(buf);
	}
	return n;
}

/*A wave table with no song that uses it (an engine left in a game with its samples, but no music):
  {0, 0}, then at least 8 {pointer, length} entries, each wave right after the one before it*/
static unsigned long FindLoneWaveTable(void)
{
	unsigned long o, best = 0;
	int bestN = 0;
	for (o = (regStart + 3) & ~3UL; o + 16 <= regEnd; o += 4)
	{
		int n = 0;
		unsigned long k = o + 8;
		if (U32(o) != 0 || U32(o + 4) != 0)
			continue;
		while (Ok(k, 16) && IsPtr(U32(k)) && U32(k + 4) > 0 && U32(k + 4) < 0x100000 &&
			(!IsPtr(U32(k + 8)) || U32(k + 8) == U32(k) + U32(k + 4)) && Ok(Off(U32(k)), U32(k + 4)))
		{
			n++;
			if (!IsPtr(U32(k + 8)))
				break;
			k += 8;
		}
		if (n > bestN)
		{
			bestN = n;
			best = o;
		}
	}
	return bestN >= 8 ? best : 0;
}

int GAXProc(const ConvContext* ctx)
{
	GaxSong banks[16];
	int numBanks, i, k, done = 0, err = 0, fx = 0, smps = 0;
	unsigned long dumped[64];
	int numDumped = 0;
	char path[1200];
	FILE* seqTxt = NULL;

	rom = ctx->romData;
	romLen = ctx->romSize;
	SetEventMap();
	regStart = ctx->part->hasFileOfs ? ctx->part->fileOfs : 0;
	regEnd = romLen;
	for (i = 0; i < (int)ctx->rom->numParts; i++)
	{
		const GLPart* p = &ctx->rom->parts[i];
		if (p->hasFileOfs && p->fileOfs > regStart && p->fileOfs < regEnd)
			regEnd = p->fileOfs;
	}
	if (!FindVersion())
	{
		printf("ERROR: no GAX version string found!\n");
		return -1;
	}
	gen = verMajor >= 3 ? GAX_VER_3 : GAX_VER_2;
	oldIns = verMajor < 3 || (verMajor == 3 && verMinor == 0);
	signedPcm = verMajor < 3;
	printf("GAX Sound Engine %d.%02d%c\n", verMajor, verMinor, verSub ? verSub : ' ');

	FindSongs();
	numBanks = FindFxBanks(banks, 16);
	printf("%d song(s), %d effect bank(s)\n", numSongs, numBanks);
	if (numSongs == 0)
	{
		unsigned long t = FindLoneWaveTable();
		if (t == 0)
			return 0;
		snprintf(path, sizeof(path), "%s/samples", ctx->outPath);
		smps = DumpSamples(t, path);
		printf("No songs; wave table at 0x%08lX: %d sample(s)\n", OfsToPtr(t), smps);
		return smps > 0 ? 1 : 0;
	}

	renders = (RenderEntry*)calloc(GAX_MAX_RENDERS, sizeof(RenderEntry));
	if (renders == NULL)
		return -1;
	numRenders = 0;
	insCacheTab = 0;

	/*collect every rendered key of every song, render them once*/
	for (i = 0; i < numSongs; i++)
	{
		InsUse use[GAX_MAX_INS];
		if (songs[i].fxBank || !LoadSteps(&songs[i]))
			continue;
		memset(use, 0, sizeof(use));
		WalkSong(&songs[i], 0, use, NULL, 0, NULL, NULL, NULL, NULL, NULL, 0);
	}
	for (k = 0; k < numRenders; k++)
	{
		RenderEntry* e = &renders[k];
		GaxIns g;
		Voice vc;
		unsigned long tab = 0;
		/*find the instrument again by its address*/
		for (i = 0; i < numSongs && !tab; i++)
		{
			int j;
			for (j = 1; j < GAX_MAX_INS; j++)
				if (U32(songs[i].ins + 4UL * j) == OfsToPtr(e->insAt))
				{
					tab = songs[i].ins;
					ReadIns(tab, j, &g);
					break;
				}
		}
		if (!tab)
			continue;
		VoiceStart(&vc, &g, e->smpTab, (long)e->key << 5, e->spt, e->rate, 0);
		RenderVoice(&vc, EnvelopeLimit(&g, e->need < 2 ? 2 : e->need), &e->r);
	}
	if (numRenders)
		printf("%d note(s) rendered\n", numRenders);

	if (gaxRaw)
	{
		snprintf(path, sizeof(path), "%s/instruments.txt", ctx->outPath);
		seqTxt = OpenOutFile(path);
	}
	for (i = 0; i < numSongs; i++)
	{
		if (songs[i].fxBank)
			continue;
		if (!LoadSteps(&songs[i]))
		{
			err = 1;
			continue;
		}
		if (ConvertSong(&songs[i], i + 1, ctx->outPath, seqTxt))
			done++;
		else
			err = 1;
	}
	if (seqTxt != NULL)
		fclose(seqTxt);

	/*sound effects*/
	for (i = 0; i < numBanks; i++)
	{
		snprintf(path, sizeof(path), numBanks > 1 ? "%s/fx%d" : "%s/fx", ctx->outPath, i + 1);
		fx += RenderFx(banks[i].ins, banks[i].smp, songs[0].fxrate ? songs[0].fxrate : songs[0].rate, path);
	}
	/*a song whose patterns are all empty (Iridion 3D "empty") shares the music's instruments: no effects*/

	/*the sample tables as they are*/
	for (i = 0; i < numSongs + numBanks; i++)
	{
		unsigned long t = i < numSongs ? songs[i].smp : banks[i - numSongs].smp;
		int seen = 0;
		for (k = 0; k < numDumped; k++)
			seen |= dumped[k] == t;
		if (seen || numDumped >= 64)
			continue;
		dumped[numDumped++] = t;
		snprintf(path, sizeof(path), numDumped > 1 ? "%s/samples%d" : "%s/samples", ctx->outPath, numDumped);
		smps += DumpSamples(t, path);
	}
	printf("GAX: %d song(s), %d sound effect(s), %d sample(s)\n", done, fx, smps);

	for (k = 0; k < numRenders; k++)
		free(renders[k].r.data);
	free(renders);
	renders = NULL;
	free(stepBuf);
	stepBuf = NULL;
	return err ? -1 : done + fx > 0;
}
