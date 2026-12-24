/*Krawall (by Sebastian Kienzl)*/
/*Krawall (Sebastian Kienzl, 2001-2005; open source since 2013 under the LGPL): an XM/S3M module player.

  Krawall's converter (krawerter) turns XM and S3M modules into data linked into the game:
  - Module: channels, orders (254 = "+++" between the songs of one module), channel panning (-64..64),
    song starts, global volume (0..128), speed, BPM, flags (instrument based = XM, linear slides, fast
    volume slides, ...), then pointers to its patterns
  - Pattern: 16 offsets (one for every 4th row), the row count, then rows packed much like S3M's: a byte of
    channel (bits 0-4), note/instrument (32), volume (64) and effect (128) flags, a 0 byte ends the row.
    Before version 2004-07-07 the row count is a byte, and note and instrument share 2 big-endian bytes
    (7 + 9 bits); later the note is a byte whose bit 7 marks a 2-byte instrument.
    Notes count 1-120 (127 = note off); S3M volumes are 0x10-0x50, S3M panning 0xC0-0xCF, XM volume columns
    are kept as they are. Effects are Krawall's own numbers (effects.h), mapped from both formats.
  - The game's one sample list (Sample: loop length, end, C-2 rate, finetune, relative note, volume,
    panning, loop type, quality; 8-bit unsigned data) and one instrument list (XM instruments: a sample
    for each of 96 notes, volume and panning envelopes as points with slopes, fadeout, vibrato).
    S3M modules play samples directly; XM modules play instruments.

  A module is converted back to the format it was made in: S3M when it is not instrument based, else XM.
  There are no names in the data: modules are numbered in ROM order (song1, song2...). Every sample is also written as a WAV
  file: "samples" for those the modules play, "fx" for the rest (the sound effects).

  The lists are found by their structure: no address is needed in the gamelist. Written from Krawall's
  source (its data structures and krawerter's conversions), with UnkrawerterGBA's notes as a reference;
  no code of either is used.*/
#include "pch.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <direct.h>
#include "Krawall.h"
#include "ARMCPU.h"

typedef struct
{
	unsigned char note, vol, fx, prm;
	unsigned short ins;
} KrwCell;

typedef struct
{
	const unsigned char* data;	/*where the module, its patterns and instruments are: the ROM, or an unpacked copy*/
	unsigned char* owned;		/*the unpacked copy (freed with the module)*/
	unsigned long dataLen;
	const unsigned long* ins;	/*its instruments (offsets in data): the game's list, or the module's own*/
	unsigned long numIns;
	unsigned long ofs, romOfs;	/*the Module in data; where it is in the ROM (a packed module: its stream)*/
	int channels, numOrders, restart, numPats;
	int instrumentBased, linear, fastVolSlides, volOpt, amiga;
	int volGlobal, speed, bpm;
	unsigned long patOfs[256];
	int patRows[256];
} KrwModule;

static unsigned char* rom;
static unsigned long romLen, regStart, regEnd;
static int oldPatterns;
static unsigned long* smpOfs;
static unsigned long numSmp;
static unsigned long* insOfs;
static unsigned long numIns;
static int packed;			/*samples hold a length instead of an end pointer; modules are compressed*/

/*A pointer as an offset in the part, or 0xFFFFFFFF*/
static unsigned long PtrOfs(unsigned long ptr)
{
	unsigned long o;
	if (!IsROMPtr(ptr))
		return 0xFFFFFFFF;
	o = ROMPtrToOfs(ptr);
	return o < romLen ? o : 0xFFFFFFFF;
}

/* ------------------------------------------------------------------------- */
/* Finding the data                                                          */
/* ------------------------------------------------------------------------- */

/*The version: the newest date in the version strings of Krawall's sources ($Id: ... $, $Date: ... $)*/
static unsigned long FindVersion(void)
{
	static const char* const tags[] = { "Krawall", "version.h", "player.c", "mixer.c", NULL };
	unsigned long i, best = 0;

	for (i = regStart; i + 5 < regEnd; i++)
	{
		unsigned long k, end;
		int known = 0, t;
		if (rom[i] != '$' || memcmp(&rom[i], "$Id: ", 5) != 0)
			continue;
		end = i + 120 < regEnd ? i + 120 : regEnd;
		for (t = 0; tags[t] != NULL && !known; t++)
		{
			size_t n = strlen(tags[t]);
			for (k = i + 5; k + n < end && !known; k++)
				if (memcmp(&rom[k], tags[t], n) == 0)
					known = 1;
		}
		if (!known)
			continue;
		for (k = i + 5; k + 10 <= end; k++)
		{
			const unsigned char* d = &rom[k];
			if (d[0] == '2' && d[1] == '0' && d[2] >= '0' && d[2] <= '9' && d[3] >= '0' && d[3] <= '9' &&
				(d[4] == '/' || d[4] == '-') && d[7] == d[4] && d[5] >= '0' && d[5] <= '1' && d[6] >= '0' && d[6] <= '9' &&
				d[8] >= '0' && d[8] <= '3' && d[9] >= '0' && d[9] <= '9')
			{
				unsigned long v = (unsigned long)(d[0] - '0') * 10000000 + (unsigned long)(d[1] - '0') * 1000000 +
					(unsigned long)(d[2] - '0') * 100000 + (unsigned long)(d[3] - '0') * 10000 + (unsigned long)(d[5] - '0') * 1000 +
					(unsigned long)(d[6] - '0') * 100 + (unsigned long)(d[8] - '0') * 10 + (unsigned long)(d[9] - '0');
				if (v > best)
					best = v;
				break;
			}
		}
	}
	return best;
}

static int PatternRows(unsigned long ptr, int old)
{
	unsigned long o = PtrOfs(ptr);
	int rows;
	if (o == 0xFFFFFFFF || o + 40 > romLen || ReadLE16(&rom[o]) != 0)
		return 0;
	rows = old ? rom[o + 32] : ReadLE16(&rom[o + 32]);
	return rows >= 1 && rows <= 256 ? rows : 0;
}

/*A Module at offset o?*/
static int ReadModule(unsigned long o, int old, KrwModule* m)
{
	const unsigned char* d = &rom[o];
	int i, maxPat = -1;

	if (o + KRW_MODULE_SIZE + 4 > regEnd)
		return 0;
	if (d[0] < 1 || d[0] > 32 || d[1] < 1 || d[363] != 0 || d[356] < 1 || d[357] < 32)
		return 0;
	for (i = 358; i < 363; i++)
		if (d[i] > 1)
			return 0;
	if ((d[367] & 0xFE) != 0x08)
		return 0;
	for (i = 0; i < d[1]; i++)
	{
		if (d[3 + i] == 255)
			return 0;
		if (d[3 + i] < 254 && d[3 + i] > maxPat)
			maxPat = d[3 + i];
	}
	if (maxPat < 0 || o + KRW_MODULE_SIZE + 4 * (maxPat + 1) > regEnd)
		return 0;
	for (i = 0; i <= maxPat; i++)
	{
		unsigned long p = ReadLE32((unsigned char*)&d[KRW_MODULE_SIZE + 4 * i]);
		int rows = PatternRows(p, old);
		if (rows == 0)
			return 0;
		if (m != NULL)
		{
			m->patOfs[i] = PtrOfs(p);
			m->patRows[i] = rows;
		}
	}
	if (m != NULL)
	{
			m->data = rom;
		m->owned = NULL;
		m->dataLen = romLen;
		m->ins = NULL;
		m->numIns = 0;
		m->ofs = m->romOfs = o;
		m->channels = d[0];
		m->numOrders = d[1];
		m->restart = d[2] < d[1] ? d[2] : 0;
		m->numPats = maxPat + 1;
		m->volGlobal = d[355];
		m->speed = d[356];
		m->bpm = d[357];
		m->instrumentBased = d[358];
		m->linear = d[359];
		m->fastVolSlides = d[360];
		m->volOpt = d[361];
		m->amiga = d[362];
	}
	return maxPat + 1;
}

static int FindModules(int old, KrwModule* list, int max)
{
	unsigned long o;
	int n = 0, pats;
	for (o = (regStart + 3) & ~3UL; o + KRW_MODULE_SIZE + 4 <= regEnd; o += 4)
	{
		if ((pats = ReadModule(o, old, n < max && list != NULL ? &list[n] : NULL)) > 0)
		{
			n++;
			o += KRW_MODULE_SIZE + 4 * pats - 4;
		}
	}
	return n;
}

static int SampleOk(unsigned long ptr)
{
	unsigned long o = PtrOfs(ptr), loopLen, end, endOfs;
	if (o == 0xFFFFFFFF || o + KRW_SAMPLE_HEADER > romLen)
		return 0;
	loopLen = ReadLE32(&rom[o]);
	end = ReadLE32(&rom[o + 4]);
	endOfs = packed ? (end <= romLen - o - KRW_SAMPLE_HEADER ? o + KRW_SAMPLE_HEADER + end : 0xFFFFFFFF) : PtrOfs(end);
	if (endOfs == 0xFFFFFFFF || endOfs <= o + KRW_SAMPLE_HEADER || loopLen > endOfs - o - KRW_SAMPLE_HEADER)
		return 0;
	if (ReadLE32(&rom[o + 8]) > 0xFFFFF || rom[o + 16] > 2 || rom[o + 17] > 1)
		return 0;
	return 1;
}

/*A sample of an instrument's note map: a few builds wrote junk into the high byte of one entry*/
static unsigned long MapSample(const unsigned char* map, int note)
{
	unsigned long s = ReadLE16((unsigned char*)&map[note * 2]);
	if (s < numSmp)
		return s;
	if ((s & 0xFF) < numSmp)
		return s & 0xFF;
	return note > 0 ? MapSample(map, note - 1) : 0;
}

static int InstrumentOk(unsigned long ptr)
{
	unsigned long o = PtrOfs(ptr);
	int k, bad = 0;
	if (o == 0xFFFFFFFF || o + KRW_INSTRUMENT_SIZE > romLen)
		return 0;
	for (k = 0; k < 96; k++)
	{
		unsigned long s = ReadLE16(&rom[o + k * 2]);
		if (s >= numSmp && ((s & 0xFF) >= numSmp || ++bad > 2))
			return 0;
	}
	for (k = 0; k < 2; k++)
	{
		int max = rom[o + 192 + k * 52 + 48];
		if (max > 11 && max != 255)
			return 0;
	}
	return 1;
}

/*The longest list of pointers to structures that pass the check*/
static unsigned long* LongestList(int (*ok)(unsigned long), unsigned long* count)
{
	unsigned long o, bestOfs = 0, best = 0, *list, k;
	for (o = (regStart + 3) & ~3UL; o + 4 <= regEnd; o += 4)
	{
		unsigned long n = 0;
		while (o + 4 * (n + 1) <= regEnd && ok(ReadLE32(&rom[o + 4 * n])))
			n++;
		if (n > best)
		{
			best = n;
			bestOfs = o;
		}
		if (n > 0)
			o += 4 * n;
	}
	*count = 0;
	if (best < 2 || (list = (unsigned long*)malloc(best * sizeof(unsigned long))) == NULL)
		return NULL;
	for (k = 0; k < best; k++)
		list[k] = PtrOfs(ReadLE32(&rom[bestOfs + 4 * k]));
	*count = best;
	printf("%s list at 0x%08lX, %lu entries\n", ok == SampleOk ? "Sample" : "Instrument", OfsToPtr(bestOfs), best);
	return list;
}

/* ------------------------------------------------------------------------- */
/* Patterns and effects                                                      */
/* ------------------------------------------------------------------------- */

static int ReadPattern(const KrwModule* m, int pat, KrwCell* cells)
{
	const unsigned char* rom = m->data;
	unsigned long romLen = m->dataLen, p = m->patOfs[pat] + (oldPatterns ? 33 : 34);
	int rows = m->patRows[pat], nch = m->channels;
	int r;
	memset(cells, 0, sizeof(KrwCell) * (size_t)rows * (size_t)nch);
	for (r = 0; r < rows; r++)
	{
		for (;;)
		{
			KrwCell dummy, *c;
			unsigned char f;
			if (p + 5 > romLen)
				return 0;
			f = rom[p++];
			if (f == 0)
				break;
			c = (f & 31) < nch ? &cells[r * nch + (f & 31)] : &dummy;
			if (f & 32)
			{
				if (oldPatterns)
				{
					unsigned int v = ReadBE16(&rom[p]);
					c->note = (unsigned char)(v >> 9);
					c->ins = (unsigned short)(v & 0x1FF);
					p += 2;
				}
				else
				{
					unsigned char n = rom[p++];
					c->note = n & 0x7F;
					c->ins = rom[p++];
					if (n & 0x80)
						c->ins |= (unsigned short)(rom[p++] << 8);
				}
			}
			if (f & 64)
				c->vol = rom[p++];
			if (f & 128)
			{
				c->fx = rom[p++];
				c->prm = rom[p++];
			}
		}
	}
	return 1;
}

/*Krawall's effect as an XM effect (0-9, A=10 ... Z=35); krawerter swapped the slides of modules
  with Amiga frequencies*/
static void XmEffect(int eff, int prm, int linear, unsigned char* fx, unsigned char* p)
{
	int e = -1, sub = -1;
	if (!linear)
	{
		static const unsigned char swap[][2] = { { KRW_EFF_PORTA_UP_XM, KRW_EFF_PORTA_DOWN_XM },
			{ KRW_EFF_PORTA_UP_XM_FINE, KRW_EFF_PORTA_DOWN_XM_FINE }, { KRW_EFF_PORTA_UP_XM_EFINE, KRW_EFF_PORTA_DOWN_XM_EFINE } };
		int k;
		for (k = 0; k < 3; k++)
			if (eff == swap[k][0])
				eff = swap[k][1];
			else if (eff == swap[k][1])
				eff = swap[k][0];
	}
	switch (eff)
	{
	case KRW_EFF_ARPEGGIO: e = 0x00; break;
	case KRW_EFF_PORTA_UP_XM: case KRW_EFF_PORTA_UP_S3M: e = 0x01; break;
	case KRW_EFF_PORTA_DOWN_XM: case KRW_EFF_PORTA_DOWN_S3M: e = 0x02; break;
	case KRW_EFF_PORTA_NOTE: e = 0x03; break;
	case KRW_EFF_VIBRATO: case KRW_EFF_FVIBRATO: e = 0x04; break;
	case KRW_EFF_VOLSLIDE_PORTA: case KRW_EFF_VOLSLIDE_PORTA_XM: e = 0x05; break;
	case KRW_EFF_VOLSLIDE_VIBRATO: case KRW_EFF_VOLSLIDE_VIBRATO_XM: e = 0x06; break;
	case KRW_EFF_TREMOLO: e = 0x07; break;
	case KRW_EFF_PAN: e = 0x08; prm = (prm * 255 + 64) / 128; if (prm > 255) prm = 255; break;
	case KRW_EFF_OFFSET: e = 0x09; break;
	case KRW_EFF_VOLSLIDE_XM: case KRW_EFF_VOLSLIDE_S3M: e = 0x0A; break;
	case KRW_EFF_PATTERN_JUMP: e = 0x0B; break;
	case KRW_EFF_VOLUME: e = 0x0C; break;
	case KRW_EFF_PATTERN_BREAK: e = 0x0D; break;
	case KRW_EFF_PORTA_UP_XM_FINE: e = 0x0E; sub = 0x1; break;
	case KRW_EFF_PORTA_DOWN_XM_FINE: e = 0x0E; sub = 0x2; break;
	case KRW_EFF_GLISSANDO: e = 0x0E; sub = 0x3; break;
	case KRW_EFF_WAVE_VIBR: e = 0x0E; sub = 0x4; break;
	case KRW_EFF_PATTERN_LOOP: e = 0x0E; sub = 0x6; break;
	case KRW_EFF_WAVE_TREMOLO: e = 0x0E; sub = 0x7; break;
	case KRW_EFF_OLD_PAN: e = 0x0E; sub = 0x8; break;
	case KRW_EFF_VOLSLIDE_UP_XM_FINE: e = 0x0E; sub = 0xA; break;
	case KRW_EFF_VOLSLIDE_DOWN_XM_FINE: e = 0x0E; sub = 0xB; break;
	case KRW_EFF_NOTE_CUT: e = 0x0E; sub = 0xC; break;
	case KRW_EFF_NOTE_DELAY: e = 0x0E; sub = 0xD; break;
	case KRW_EFF_PATTERN_DELAY: e = 0x0E; sub = 0xE; break;
	case KRW_EFF_SPEED: case KRW_EFF_BPM: case KRW_EFF_SPEEDBPM: e = 0x0F; break;
	case KRW_EFF_GLOBAL_VOL: e = 0x10; break;
	case KRW_EFF_GLOBAL_VOLSLIDE: e = 0x11; break;
	case KRW_EFF_CHANNEL_VOL: e = 0x12; break;
	case KRW_EFF_CHANNEL_VOLSLIDE: e = 0x13; break;
	case KRW_EFF_ENV_SETPOS: e = 0x15; break;
	case KRW_EFF_PANSLIDE: e = 0x19; break;
	case KRW_EFF_RETRIG:	/*E9x and Rxy both became this*/
		if (prm >= 1 && prm <= 15)
		{
			e = 0x0E;
			sub = 0x9;
		}
		else
			e = 0x1B;
		break;
	case KRW_EFF_TREMOR: e = 0x1D; break;
	case KRW_EFF_PORTA_UP_XM_EFINE: e = 0x21; sub = 0x1; break;
	case KRW_EFF_PORTA_DOWN_XM_EFINE: e = 0x21; sub = 0x2; break;
	case KRW_EFF_WAVE_PANBRELLO: e = 0x21; sub = 0x5; break;
	case KRW_EFF_PATTERN_DELAYF: e = 0x21; sub = 0x6; break;
	case KRW_EFF_OFFSET_HIGH: e = 0x21; sub = 0xA; break;
	case KRW_EFF_PANBRELLO: e = 0x22; break;
	case KRW_EFF_MARK: e = 0x23; break;
	default: break;
	}
	if (e < 0 || (e == 0 && prm == 0))
	{
		*fx = 0;
		*p = 0;
		return;
	}
	*fx = (unsigned char)e;
	*p = (unsigned char)(sub >= 0 ? (sub << 4) | (prm & 15) : prm);
}

/*Krawall's effect as an S3M effect (A=1 ... Z=26)*/
static void S3mEffect(int eff, int prm, unsigned char* fx, unsigned char* p)
{
	int e = 0, sub = -1;
	switch (eff)
	{
	case KRW_EFF_SPEED: e = 1; break;
	case KRW_EFF_SPEEDBPM: e = prm < 32 ? 1 : 20; break;
	case KRW_EFF_PATTERN_JUMP: e = 2; break;
	case KRW_EFF_PATTERN_BREAK: e = 3; break;
	case KRW_EFF_VOLSLIDE_S3M: case KRW_EFF_VOLSLIDE_XM: e = 4; break;
	case KRW_EFF_VOLSLIDE_DOWN_XM_FINE: e = 4; prm = 0xF0 | (prm & 15); break;
	case KRW_EFF_VOLSLIDE_UP_XM_FINE: e = 4; prm = ((prm & 15) << 4) | 0x0F; break;
	case KRW_EFF_PORTA_DOWN_S3M: case KRW_EFF_PORTA_DOWN_XM: e = 5; break;
	case KRW_EFF_PORTA_DOWN_XM_FINE: e = 5; prm = 0xF0 | (prm & 15); break;
	case KRW_EFF_PORTA_DOWN_XM_EFINE: e = 5; prm = 0xE0 | (prm & 15); break;
	case KRW_EFF_PORTA_UP_S3M: case KRW_EFF_PORTA_UP_XM: e = 6; break;
	case KRW_EFF_PORTA_UP_XM_FINE: e = 6; prm = 0xF0 | (prm & 15); break;
	case KRW_EFF_PORTA_UP_XM_EFINE: e = 6; prm = 0xE0 | (prm & 15); break;
	case KRW_EFF_PORTA_NOTE: e = 7; break;
	case KRW_EFF_VIBRATO: e = 8; break;
	case KRW_EFF_TREMOR: e = 9; break;
	case KRW_EFF_ARPEGGIO: e = 10; break;
	case KRW_EFF_VOLSLIDE_VIBRATO: case KRW_EFF_VOLSLIDE_VIBRATO_XM: e = 11; break;
	case KRW_EFF_VOLSLIDE_PORTA: case KRW_EFF_VOLSLIDE_PORTA_XM: e = 12; break;
	case KRW_EFF_CHANNEL_VOL: e = 13; break;
	case KRW_EFF_CHANNEL_VOLSLIDE: e = 14; break;
	case KRW_EFF_OFFSET: e = 15; break;
	case KRW_EFF_PANSLIDE: e = 16; break;
	case KRW_EFF_RETRIG: e = 17; break;
	case KRW_EFF_TREMOLO: e = 18; break;
	case KRW_EFF_GLISSANDO: e = 19; sub = 0x1; break;
	case KRW_EFF_WAVE_VIBR: e = 19; sub = 0x3; break;
	case KRW_EFF_WAVE_TREMOLO: e = 19; sub = 0x4; break;
	case KRW_EFF_WAVE_PANBRELLO: e = 19; sub = 0x5; break;
	case KRW_EFF_PATTERN_DELAYF: e = 19; sub = 0x6; break;
	case KRW_EFF_OLD_PAN: e = 19; sub = 0x8; break;
	case KRW_EFF_OFFSET_HIGH: e = 19; sub = 0xA; break;
	case KRW_EFF_PATTERN_LOOP: e = 19; sub = 0xB; break;
	case KRW_EFF_NOTE_CUT: e = 19; sub = 0xC; break;
	case KRW_EFF_NOTE_DELAY: e = 19; sub = 0xD; break;
	case KRW_EFF_PATTERN_DELAY: e = 19; sub = 0xE; break;
	case KRW_EFF_BPM: e = 20; break;
	case KRW_EFF_FVIBRATO: e = 21; break;
	case KRW_EFF_GLOBAL_VOL: e = 22; break;
	case KRW_EFF_GLOBAL_VOLSLIDE: e = 23; break;
	case KRW_EFF_PAN: e = 24; break;
	case KRW_EFF_PANBRELLO: e = 25; break;
	case KRW_EFF_MARK: e = 26; break;
	default: break;
	}
	*fx = (unsigned char)e;
	*p = (unsigned char)(e == 0 ? 0 : sub >= 0 ? (sub << 4) | (prm & 15) : prm);
}

/* ------------------------------------------------------------------------- */
/* Samples and instruments                                                   */
/* ------------------------------------------------------------------------- */

typedef struct
{
	unsigned long data, len, loopStart, loopLen, c2Freq;
	int fine, rel, vol, pan, loop;
} KrwSample;

static void GetSample(unsigned long s, KrwSample* k)
{
	unsigned long o = smpOfs[s];
	k->loopLen = ReadLE32(&rom[o]);
	k->len = packed ? ReadLE32(&rom[o + 4]) : PtrOfs(ReadLE32(&rom[o + 4])) - o - KRW_SAMPLE_HEADER;
	k->c2Freq = ReadLE32(&rom[o + 8]);
	k->fine = (signed char)rom[o + 12];
	k->rel = (signed char)rom[o + 13];
	k->vol = rom[o + 14] > 64 ? 64 : rom[o + 14];
	k->pan = (signed char)rom[o + 15];
	k->loop = k->loopLen > 0 ? rom[o + 16] : 0;
	k->data = o + KRW_SAMPLE_HEADER;
	k->loopStart = k->loop ? k->len - k->loopLen : 0;
	if (!k->loop)
		k->loopLen = 0;
}

/*The samples as WAV files: those the modules play (wantUsed = 1, folder "samples"), or those no module
  plays (wantUsed = 0, folder "fx": the sound effects)*/
static int WriteSampleWavs(const char* outPath, const unsigned char* used, int wantUsed)
{
	const char* folder = wantUsed ? "samples" : "fx";
	char path[1200];
	unsigned long s;
	int n = 0;
	for (s = 0; s < numSmp; s++)
	{
		KrwSample k;
		if ((used[s] != 0) != (wantUsed != 0))
			continue;
		GetSample(s, &k);
		if (k.len == 0)
			continue;
		if (n == 0)
		{
			snprintf(path, sizeof(path), "%s/%s", outPath, folder);
			_mkdir(path);
		}
		snprintf(path, sizeof(path), "%s/%s/sample_%08lX.wav", outPath, folder, OfsToPtr(smpOfs[s]));
		if (WriteWAV8(path, &rom[k.data], k.len, k.c2Freq ? k.c2Freq : 8363, k.loop != 0, k.loopStart, k.loopStart + k.loopLen))
			n++;
	}
	return n;
}

/* ------------------------------------------------------------------------- */
/* Writing modules                                                           */
/* ------------------------------------------------------------------------- */

typedef struct
{
	unsigned char* d;
	size_t len, cap;
} Buf;

static void Put(Buf* b, const void* p, size_t n)
{
	if (b->len + n > b->cap)
	{
		size_t cap = b->cap ? b->cap * 2 : 65536;
		unsigned char* nd;
		while (cap < b->len + n)
			cap *= 2;
		nd = (unsigned char*)realloc(b->d, cap);
		if (nd == NULL)
			return;
		b->d = nd;
		b->cap = cap;
	}
	if (p != NULL)
		memcpy(b->d + b->len, p, n);
	else
		memset(b->d + b->len, 0, n);
	b->len += n;
}

static void Put8(Buf* b, unsigned int v) { unsigned char c = (unsigned char)v; Put(b, &c, 1); }
static void Put16(Buf* b, unsigned int v) { Put8(b, v & 0xFF); Put8(b, (v >> 8) & 0xFF); }
static void Put32(Buf* b, unsigned long v) { Put16(b, (unsigned int)(v & 0xFFFF)); Put16(b, (unsigned int)(v >> 16)); }
static void PutStr(Buf* b, const char* s, size_t n) { size_t l = strlen(s); Put(b, s, l < n ? l : n); if (l < n) Put(b, NULL, n - l); }
static void Align16(Buf* b) { while (b->len & 15) Put8(b, 0); }

static int SaveBuf(const char* path, Buf* b)
{
	FILE* f = OpenOutFile(path);
	int ok;
	if (f == NULL)
	{
		printf("ERROR: Unable to write to file %s!\n", path);
		return 0;
	}
	ok = fwrite(b->d, 1, b->len, f) == b->len;
	fclose(f);
	return ok;
}

/*Instrument numbers of the cells (1-based, into the game's lists) as numbers of the module's own list*/
static int Renumber(KrwCell** pats, const KrwModule* m, unsigned long listLen, unsigned short* local, unsigned long* globalOf)
{
	int p, n = 0;
	unsigned long g, cells, missing = 0;
	for (g = 0; g < listLen; g++)
		local[g] = 0;
	for (p = 0; p < m->numPats; p++)
		for (cells = 0; cells < (unsigned long)m->patRows[p] * m->channels; cells++)
		{
			unsigned int i = pats[p][cells].ins;
			if (i > 0 && i <= listLen)
				local[i - 1] = 1;
		}
	for (g = 0; g < listLen; g++)
		if (local[g])
		{
			globalOf[n] = g;
			local[g] = (unsigned short)++n;
		}
	for (p = 0; p < m->numPats; p++)
		for (cells = 0; cells < (unsigned long)m->patRows[p] * m->channels; cells++)
		{
			KrwCell* c = &pats[p][cells];
			if (c->ins > listLen)
				missing++;
			c->ins = c->ins > 0 && c->ins <= listLen ? local[c->ins - 1] : 0;
		}
	if (missing)
		printf("WARNING: %lu note(s) play %s beyond the list; they are left without one\n", missing, listLen == numSmp ? "samples" : "instruments");
	return n;
}

static int WriteS3M(const char* path, const char* title, const KrwModule* m, KrwCell** pats, unsigned char* used)
{
	const unsigned char* d = &m->data[m->ofs];
	unsigned short* local = (unsigned short*)calloc(numSmp + 1, sizeof(unsigned short));
	unsigned long* globalOf = (unsigned long*)calloc(numSmp + 1, sizeof(unsigned long));
	unsigned long* smpPos;
	size_t paraIns, paraPat, *patPos;
	int numSmpLocal, ordNum, i, p, r, c, ok, left = 0, right = 8;
	Buf b = { 0 };

	if (local == NULL || globalOf == NULL)
	{
		free(local);
		free(globalOf);
		return 0;
	}
	numSmpLocal = Renumber(pats, m, numSmp, local, globalOf);
	ordNum = (m->numOrders + 1) & ~1;
	smpPos = (unsigned long*)calloc((size_t)numSmpLocal + 1, sizeof(unsigned long));
	patPos = (size_t*)calloc((size_t)m->numPats + 1, sizeof(size_t));

	PutStr(&b, title, 28);
	Put8(&b, 0x1A);
	Put8(&b, 16);
	Put16(&b, 0);
	Put16(&b, (unsigned int)ordNum);
	Put16(&b, (unsigned int)numSmpLocal);
	Put16(&b, (unsigned int)m->numPats);
	Put16(&b, (m->volOpt ? 8 : 0) | (m->amiga ? 16 : 0) | (m->fastVolSlides ? 64 : 0));
	Put16(&b, 0x1320);
	Put16(&b, 2);						/*unsigned samples*/
	Put(&b, "SCRM", 4);
	Put8(&b, m->volGlobal >= 128 ? 64 : (unsigned int)m->volGlobal / 2);
	Put8(&b, (unsigned int)m->speed);
	Put8(&b, (unsigned int)m->bpm);
	Put8(&b, 0x80 | 0x30);				/*stereo*/
	Put8(&b, 0);
	Put8(&b, 252);						/*channel panning follows*/
	Put(&b, NULL, 8);
	Put16(&b, 0);
	for (c = 0; c < 32; c++)
	{
		int pan = (signed char)d[259 + c];
		if (c >= m->channels)
			Put8(&b, 255);
		else if (pan < 0)
			Put8(&b, (unsigned int)(left++ & 7));
		else
			Put8(&b, (unsigned int)(8 + (right++ & 7)));
	}
	for (i = 0; i < ordNum; i++)
		Put8(&b, i < m->numOrders ? d[3 + i] : 255);
	paraIns = b.len;
	Put(&b, NULL, 2 * (size_t)numSmpLocal);
	paraPat = b.len;
	Put(&b, NULL, 2 * (size_t)m->numPats);
	for (c = 0; c < 32; c++)
	{
		int pan = (signed char)d[259 + c], v = pan == 0 ? 8 : ((pan + 64) * 15 + 64) / 128;
		Put8(&b, 0x20 | (unsigned int)(v < 0 ? 0 : v > 15 ? 15 : v));
	}

	/*sample headers*/
	for (i = 0; i < numSmpLocal; i++)
	{
		KrwSample k;
		Align16(&b);
		if (b.d)
			WriteLE16(&b.d[paraIns + 2 * i], (unsigned int)(b.len >> 4));
		GetSample(globalOf[i], &k);
		used[globalOf[i]] = 1;
		smpPos[i] = (unsigned long)b.len;
		Put8(&b, 1);
		{
			char fn[16];
			snprintf(fn, sizeof(fn), "S%03lu.raw", globalOf[i]);
			PutStr(&b, fn, 12);
		}
		Put(&b, NULL, 3);					/*data position, set below*/
		Put32(&b, k.len);
		Put32(&b, k.loopStart);
		Put32(&b, k.loopStart + k.loopLen);
		Put8(&b, (unsigned int)k.vol);
		Put8(&b, 0);
		Put8(&b, 0);
		Put8(&b, k.loop ? 1 : 0);
		Put32(&b, k.c2Freq ? k.c2Freq : 8363);
		Put(&b, NULL, 12);
		{
			char nm[32];
			snprintf(nm, sizeof(nm), "Sample %lu", globalOf[i]);
			PutStr(&b, nm, 28);
		}
		Put(&b, "SCRS", 4);
	}

	/*patterns*/
	for (p = 0; p < m->numPats; p++)
	{
		size_t start;
		Align16(&b);
		if (b.d)
			WriteLE16(&b.d[paraPat + 2 * p], (unsigned int)(b.len >> 4));
		start = b.len;
		Put16(&b, 0);
		for (r = 0; r < 64; r++)
		{
			for (c = 0; r < m->patRows[p] && c < m->channels; c++)
			{
				const KrwCell* x = &pats[p][r * m->channels + c];
				unsigned char f = (unsigned char)c, fx, prm, vol = 0;
				int hasVol = 0;
				S3mEffect(x->fx, x->prm, &fx, &prm);
				if (x->vol >= 0x10 && x->vol <= 0x50)
				{
					vol = (unsigned char)(x->vol - 0x10);
					hasVol = 1;
				}
				else if (x->vol >= 0xC0 && x->vol <= 0xCF)
				{
					vol = (unsigned char)(128 + ((x->vol - 0xC0) * 64 + 7) / 15);
					hasVol = 1;
				}
				if (x->fx == KRW_EFF_VOLUME && !hasVol)
				{
					vol = (unsigned char)(x->prm > 64 ? 64 : x->prm);
					hasVol = 1;
				}
				if (x->note || x->ins)
					f |= 32;
				if (hasVol)
					f |= 64;
				if (fx)
					f |= 128;
				if (!(f & 0xE0))
					continue;
				Put8(&b, f);
				if (f & 32)
				{
					if (x->note == 0)
						Put8(&b, 255);
					else if (x->note >= 127)
						Put8(&b, 254);
					else
						Put8(&b, (unsigned int)((((x->note - 1) / 12) << 4) | ((x->note - 1) % 12)));
					Put8(&b, x->ins);
				}
				if (f & 64)
					Put8(&b, vol);
				if (f & 128)
				{
					Put8(&b, fx);
					Put8(&b, prm);
				}
			}
			Put8(&b, 0);
		}
		if (b.d)
			WriteLE16(&b.d[start], (unsigned int)(b.len - start));
	}

	/*sample data*/
	for (i = 0; i < numSmpLocal; i++)
	{
		KrwSample k;
		GetSample(globalOf[i], &k);
		Align16(&b);
		if (b.d)
		{
			unsigned long para = (unsigned long)(b.len >> 4);
			b.d[smpPos[i] + 13] = (unsigned char)(para >> 16);
			WriteLE16(&b.d[smpPos[i] + 14], (unsigned int)(para & 0xFFFF));
		}
		Put(&b, &rom[k.data], k.len);
	}

	ok = b.d != NULL && SaveBuf(path, &b);
	free(b.d);
	free(local);
	free(globalOf);
	free(smpPos);
	free(patPos);
	return ok;
}

static void PutXmEnvelope(Buf* b, const unsigned char* e, int* points, int* sus, int* ls, int* le, int* flags)
{
	int k, max = e[48];
	*points = max == 255 ? 0 : max + 1;
	for (k = 0; k < 12; k++)
	{
		unsigned int coord = ReadLE16((unsigned char*)&e[k * 4]);
		Put16(b, k < *points ? coord & 0x1FF : 0);
		Put16(b, k < *points ? coord >> 9 : 0);
	}
	*sus = e[49];
	*ls = e[50];
	*le = max == 255 ? 0 : max;
	*flags = *points ? e[51] & 7 : 0;
}

static int WriteXM(const char* path, const char* title, const KrwModule* m, KrwCell** pats, unsigned char* used)
{
	const unsigned char* d = &m->data[m->ofs];
	const unsigned char* base = m->data;
	unsigned short* local = (unsigned short*)calloc(m->numIns + 1, sizeof(unsigned short));
	unsigned long* globalOf = (unsigned long*)calloc(m->numIns + 1, sizeof(unsigned long));
	int numInsLocal, nch = (m->channels + 1) & ~1, i, p, r, c, ok, numOrd = 0;
	unsigned char ord[256];
	Buf b = { 0 };

	if (local == NULL || globalOf == NULL)
	{
		free(local);
		free(globalOf);
		return 0;
	}
	numInsLocal = Renumber(pats, m, m->numIns, local, globalOf);
	for (i = 0; i < m->numOrders; i++)		/*XM has no "+++" orders*/
		if (d[3 + i] < 254)
			ord[numOrd++] = d[3 + i];

	Put(&b, "Extended Module: ", 17);
	PutStr(&b, title, 20);
	Put8(&b, 0x1A);
	PutStr(&b, "GBA2MID", 20);
	Put16(&b, 0x0104);
	Put32(&b, 276);
	Put16(&b, (unsigned int)numOrd);
	Put16(&b, (unsigned int)(m->restart < numOrd ? m->restart : 0));
	Put16(&b, (unsigned int)nch);
	Put16(&b, (unsigned int)m->numPats);
	Put16(&b, (unsigned int)numInsLocal);
	Put16(&b, m->linear ? 1 : 0);
	Put16(&b, (unsigned int)m->speed);
	Put16(&b, (unsigned int)m->bpm);
	Put(&b, ord, (size_t)numOrd);
	Put(&b, NULL, 256 - (size_t)numOrd);

	for (p = 0; p < m->numPats; p++)
	{
		size_t sizePos;
		Put32(&b, 9);
		Put8(&b, 0);
		Put16(&b, (unsigned int)m->patRows[p]);
		sizePos = b.len;
		Put16(&b, 0);
		for (r = 0; r < m->patRows[p]; r++)
			for (c = 0; c < nch; c++)
			{
				KrwCell none = { 0 };
				const KrwCell* x = c < m->channels ? &pats[p][r * m->channels + c] : &none;
				unsigned char fx, prm, note = x->note >= 127 ? 97 : x->note > 96 ? 0 : x->note, f = 0x80;
				XmEffect(x->fx, x->prm, m->linear, &fx, &prm);
				if (note) f |= 1;
				if (x->ins) f |= 2;
				if (x->vol) f |= 4;
				if (fx) f |= 8;
				if (prm) f |= 16;
				Put8(&b, f);
				if (note) Put8(&b, note);
				if (x->ins) Put8(&b, x->ins);
				if (x->vol) Put8(&b, x->vol);
				if (fx) Put8(&b, fx);
				if (prm) Put8(&b, prm);
			}
		if (b.d)
			WriteLE16(&b.d[sizePos], (unsigned int)(b.len - sizePos - 2));
	}

	for (i = 0; i < numInsLocal; i++)
	{
		unsigned long io = m->ins[globalOf[i]], smps[96];
		unsigned char keymap[96];
		int numS = 0, k, n, pts, sus, ls, le, vflags, pflags, ppts, psus, pls, ple;
		char nm[32];
		size_t envPos;

		for (n = 0; n < 96; n++)
		{
			unsigned long s = MapSample(&base[io], n);
			for (k = 0; k < numS && smps[k] != s; k++)
				;
			if (k == numS)
				smps[numS++] = s;
			keymap[n] = (unsigned char)k;
		}
		Put32(&b, 263);
		snprintf(nm, sizeof(nm), "Instrument %lu", globalOf[i]);
		PutStr(&b, nm, 22);
		Put8(&b, 0);
		Put16(&b, (unsigned int)numS);
		Put32(&b, 40);
		Put(&b, keymap, 96);
		PutXmEnvelope(&b, &base[io + 192], &pts, &sus, &ls, &le, &vflags);
		PutXmEnvelope(&b, &base[io + 192 + 52], &ppts, &psus, &pls, &ple, &pflags);
		envPos = b.len;
		Put8(&b, (unsigned int)pts);
		Put8(&b, (unsigned int)ppts);
		Put8(&b, (unsigned int)sus);
		Put8(&b, (unsigned int)ls);
		Put8(&b, (unsigned int)le);
		Put8(&b, (unsigned int)psus);
		Put8(&b, (unsigned int)pls);
		Put8(&b, (unsigned int)ple);
		Put8(&b, (unsigned int)vflags);
		Put8(&b, (unsigned int)pflags);
		(void)envPos;
		Put8(&b, base[io + 298]);			/*vibrato type, sweep, depth, rate*/
		Put8(&b, base[io + 299]);
		Put8(&b, base[io + 300]);
		Put8(&b, base[io + 301]);
		Put16(&b, ReadLE16((unsigned char*)&base[io + 296]));	/*fadeout*/
		Put(&b, NULL, 22);

		for (k = 0; k < numS; k++)
		{
			KrwSample s;
			int pan;
			GetSample(smps[k], &s);
			used[smps[k]] = 1;
			pan = s.pan * 2 + 128;
			Put32(&b, s.len);
			Put32(&b, s.loopStart);
			Put32(&b, s.loopLen);
			Put8(&b, (unsigned int)s.vol);
			Put8(&b, (unsigned int)(s.fine & 0xFF));
			Put8(&b, (unsigned int)(s.loop > 2 ? 0 : s.loop));
			Put8(&b, (unsigned int)(pan < 0 ? 0 : pan > 255 ? 255 : pan));
			Put8(&b, (unsigned int)(s.rel & 0xFF));
			Put8(&b, 0);
			snprintf(nm, sizeof(nm), "Sample %lu", smps[k]);
			PutStr(&b, nm, 22);
		}
		for (k = 0; k < numS; k++)
		{
			KrwSample s;
			unsigned long j;
			signed char prev = 0;
			GetSample(smps[k], &s);
			for (j = 0; j < s.len; j++)
			{
				signed char v = (signed char)(rom[s.data + j] ^ 0x80);
				Put8(&b, (unsigned char)(v - prev));
				prev = v;
			}
		}
	}

	ok = b.d != NULL && SaveBuf(path, &b);
	free(b.d);
	free(local);
	free(globalOf);
	return ok;
}

/* ------------------------------------------------------------------------- */
/* Packed modules (Big Mutha Truckers, Princess Natasha, Street Racing       */
/* Syndicate, M&M's Break 'Em)                                               */
/* ------------------------------------------------------------------------- */

/*These games built Krawall into their own loader: a sample's second word is its length, and each module
  is a blob {u8 nSamples, u8 sampleIndex[nSamples], pad to 4, u24 unpacked size, compressed stream}. The
  stream (it starts with 01 01 08 80) is unpacked by an ARM routine the game copies to IWRAM. Unpacked:
  the patterns (from offset 0), the Module (0x170 bytes: +0x16C = instrument pointer, set at load; pattern
  offsets from +0x170), the module's own instruments (0x130 each), then u8 instrument count, u8 pattern
  count. Here the game's routine is run on GBAMLIB's ARM interpreter (Will's research notes,
  krawall-technical-reference.md, section 5).*/

/*The start of the decompressor (byte-identical in all four games)*/
static const unsigned char packDecomp[16] = { 0xFF, 0x5F, 0x2D, 0xE9, 0x44, 0xD0, 0x4D, 0xE2, 0x00, 0xA0, 0xA0, 0xE3, 0x02, 0x41, 0xA0, 0xE3 };
static const unsigned char packStream[4] = { 0x01, 0x01, 0x08, 0x80 };

#define PACK_DEST	0x02004000u
#define PACK_MAX	(ARM_EWRAM_SIZE - 0x4000)

/*Where the decompressor runs: the IWRAM image in the ROM and the routine's IWRAM address. The image's
  ROM address and the routine's address are both literals in the game's code (its start-up copy and
  the call): the pair that puts the routine where it is in the ROM is the one*/
static int FindDecompressor(unsigned long* lma, uint32_t* entry)
{
	unsigned long o, d, n = romLen / 4, k;
	unsigned char* cand;

	for (d = 0; d + sizeof(packDecomp) <= romLen; d += 4)
		if (memcmp(&rom[d], packDecomp, sizeof(packDecomp)) == 0)
			break;
	if (d + sizeof(packDecomp) > romLen || (cand = (unsigned char*)calloc(ARM_IWRAM_SIZE / 4, 1)) == NULL)
		return 0;
	for (o = 0; o < n; o++)
	{
		unsigned long w = ReadLE32(&rom[o * 4]);
		if (w >= 0x03000000 && w < 0x03000000 + ARM_IWRAM_SIZE && !(w & 3))
			cand[(w - 0x03000000) / 4] = 1;
	}
	for (o = 0; o < n; o++)
	{
		unsigned long w = ReadLE32(&rom[o * 4]);
		if (w < 0x08000000 || w - 0x08000000 > d)
			continue;
		k = d - (w - 0x08000000);
		if (k < ARM_IWRAM_SIZE && !(k & 3) && cand[k / 4])
		{
			*lma = w - 0x08000000;
			*entry = 0x03000000 + (uint32_t)k;
			free(cand);
			return 1;
		}
	}
	free(cand);
	return 0;
}

/*Unpacks the stream at p (its u24 size) and checks that it is a module*/
static int UnpackModule(ArmCpu* cpu, unsigned long lma, uint32_t entry, unsigned long p, KrwModule* m)
{
	unsigned long size = rom[p] | (rom[p + 1] << 8) | ((unsigned long)rom[p + 2] << 16), modOfs, insOfs0, k, imgLen;
	unsigned char* d;
	int npat, ninst, i, maxPat = -1;
	uint32_t args[2];

	if (size < 0x172 || size > PACK_MAX)
		return 0;
	ArmInit(cpu, rom, romLen);
	imgLen = romLen - lma < ARM_IWRAM_SIZE ? romLen - lma : ARM_IWRAM_SIZE;
	memcpy(cpu->iwram, &rom[lma], imgLen);
	args[0] = OfsToPtr(p);
	args[1] = PACK_DEST;
	if (ArmCall(cpu, entry, args, 2, 50000000ULL) < 0)
		return 0;
	d = &cpu->ewram[PACK_DEST & (ARM_EWRAM_SIZE - 1)];
	npat = d[size - 1];
	ninst = d[size - 2];
	if (npat == 0 || (unsigned long)npat * 4 + 0x172 + (unsigned long)ninst * 0x130 > size)
		return 0;
	modOfs = size - (npat * 4 + 0x172) - (unsigned long)ninst * 0x130;
	insOfs0 = modOfs + 0x170 + npat * 4;
	if (d[modOfs] < 1 || d[modOfs] > 32 || d[modOfs + 1] < 1 || d[modOfs + 356] < 1)
		return 0;
	for (i = 358; i < 363; i++)
		if (d[modOfs + i] > 1)
			return 0;
	for (i = 0; i < d[modOfs + 1]; i++)
		if (d[modOfs + 3 + i] < 254 && d[modOfs + 3 + i] > maxPat)
			maxPat = d[modOfs + 3 + i];
	if (maxPat < 0 || maxPat >= npat)
		return 0;

	memset(m, 0, sizeof(*m));
	if ((m->owned = (unsigned char*)malloc(size + (size_t)ninst * sizeof(unsigned long))) == NULL)
		return 0;
	memcpy(m->owned, d, size);
	m->data = m->owned;
	m->dataLen = size;
	m->ins = (unsigned long*)(void*)NULL;
	{
		unsigned long* ins = (unsigned long*)malloc(((size_t)ninst + 1) * sizeof(unsigned long));
		if (ins == NULL)
		{
			free(m->owned);
			return 0;
		}
		for (k = 0; k < (unsigned long)ninst; k++)
			ins[k] = insOfs0 + k * 0x130;
		m->ins = ins;
		m->numIns = (unsigned long)ninst;
	}
	m->ofs = modOfs;
	m->romOfs = p;
	for (i = 0; i <= maxPat; i++)
	{
		unsigned long po = ReadLE32(&m->owned[modOfs + 0x170 + 4 * i]);
		if (po + 40 > modOfs || ReadLE16(&m->owned[po]) != 0 || ReadLE16(&m->owned[po + 32]) < 1 || ReadLE16(&m->owned[po + 32]) > 256)
		{
			free(m->owned);
			free((void*)m->ins);
			return 0;
		}
		m->patOfs[i] = po;
		m->patRows[i] = ReadLE16(&m->owned[po + 32]);
	}
	m->channels = d[modOfs];
	m->numOrders = d[modOfs + 1];
	m->restart = d[modOfs + 2] < d[modOfs + 1] ? d[modOfs + 2] : 0;
	m->numPats = maxPat + 1;
	m->volGlobal = d[modOfs + 355];
	m->speed = d[modOfs + 356];
	m->bpm = d[modOfs + 357];
	m->instrumentBased = d[modOfs + 358];
	m->linear = d[modOfs + 359];
	m->fastVolSlides = d[modOfs + 360];
	m->volOpt = d[modOfs + 361];
	m->amiga = d[modOfs + 362];
	return 1;
}

static int FindPackedModules(KrwModule* list, int max)
{
	unsigned long lma, p;
	uint32_t entry;
	ArmCpu* cpu;
	int n = 0;

	if (!FindDecompressor(&lma, &entry))
		return -1;
	printf("Packed modules: decompressor at 0x%08lX, run from 0x%08lX\n", OfsToPtr(lma + (entry - 0x03000000)), (unsigned long)entry);
	if ((cpu = (ArmCpu*)malloc(sizeof(ArmCpu))) == NULL)
		return 0;
	for (p = (regStart + 3) & ~3UL; p + 8 <= regEnd && n < max; p += 4)
		if (memcmp(&rom[p + 3], packStream, 4) == 0 && UnpackModule(cpu, lma, entry, p, &list[n]))
			n++;
	free(cpu);
	return n;
}

static void FreeModule(KrwModule* m)
{
	free(m->owned);
	if (m->owned != NULL)
		free((void*)m->ins);
	m->owned = NULL;
}

/* ------------------------------------------------------------------------- */
/* The handler                                                               */
/* ------------------------------------------------------------------------- */

int KrawallProc(const ConvContext* ctx)
{
	KrwModule* mods;
	unsigned long version;
	unsigned char* used = NULL;
	int numMods, i, done = 0, fx = 0, xm = 0;
	size_t k;

	rom = ctx->romData;
	romLen = ctx->romSize;
	regStart = ctx->part->hasFileOfs ? ctx->part->fileOfs : 0;
	regEnd = romLen;
	for (k = 0; k < ctx->rom->numParts; k++)
	{
		const GLPart* p = &ctx->rom->parts[k];
		if (p->hasFileOfs && p->fileOfs > regStart && p->fileOfs < regEnd)
			regEnd = p->fileOfs;
	}
	smpOfs = insOfs = NULL;
	numSmp = numIns = 0;
	packed = 0;

	mods = (KrwModule*)calloc(256, sizeof(KrwModule));
	if (mods == NULL)
		return -1;
	version = FindVersion();
	if (version != 0)
	{
		oldPatterns = version < KRW_NEW_PATTERNS;
		numMods = FindModules(oldPatterns, mods, 256);
	}
	else
	{
		/*no version string: the pattern format that finds more modules*/
		int nNew = FindModules(0, NULL, 0), nOld = FindModules(1, NULL, 0);
		oldPatterns = nOld > nNew;
		numMods = FindModules(oldPatterns, mods, 256);
	}
	if (numMods > 256)
		numMods = 256;
	if (numMods == 0 && version == 0)
	{
		/*no plain modules: the packed modules of Synk, Kienzl & Prohaszka's own loader*/
		int n = FindPackedModules(mods, 256);
		if (n > 0)
		{
			packed = 1;
			oldPatterns = 0;
			numMods = n;
		}
	}
	if (version != 0)
		printf("Krawall %04lu-%02lu-%02lu", version / 10000, version / 100 % 100, version % 100);
	else
		printf("Krawall (no version string)");
	printf(", %s patterns, %d %smodule(s)\n", oldPatterns ? "old" : "new", numMods, packed ? "packed " : "");

	smpOfs = LongestList(SampleOk, &numSmp);
	if (smpOfs == NULL)
	{
		printf("ERROR: no sample list found!\n");
		for (i = 0; i < numMods; i++)
			FreeModule(&mods[i]);
		free(mods);
		return -1;
	}
	for (i = 0; i < numMods; i++)
		xm |= mods[i].instrumentBased && !packed;
	if (xm && (insOfs = LongestList(InstrumentOk, &numIns)) == NULL)
		printf("WARNING: no instrument list found; the XM modules are skipped\n");
	if (!packed)
		for (i = 0; i < numMods; i++)
		{
			mods[i].ins = insOfs;
			mods[i].numIns = numIns;
		}
	used = (unsigned char*)calloc(numSmp, 1);

	for (i = 0; i < numMods && used != NULL; i++)
	{
		KrwModule* m = &mods[i];
		KrwCell* pats[256];
		char path[1200], title[32];
		int p, ok = 1;

		if (m->instrumentBased && m->ins == NULL)
			continue;
		for (p = 0; p < m->numPats; p++)
		{
			pats[p] = (KrwCell*)malloc(sizeof(KrwCell) * (size_t)m->patRows[p] * (size_t)m->channels);
			if (pats[p] == NULL || !ReadPattern(m, p, pats[p]))
				ok = 0;
		}
		snprintf(title, sizeof(title), "Song %d", i + 1);
		snprintf(path, sizeof(path), "%s/song%d.%s", ctx->outPath, i + 1, m->instrumentBased ? "xm" : "s3m");
		if (ok)
			ok = m->instrumentBased ? WriteXM(path, title, m, pats, used) : WriteS3M(path, title, m, pats, used);
		printf("  %s (0x%08lX): %s, %d channels, %d orders, %d patterns%s\n", title, OfsToPtr(m->romOfs),
			m->instrumentBased ? "XM" : "S3M", m->channels, m->numOrders, m->numPats, ok ? "" : " - FAILED");
		if (ok)
			done++;
		for (p = 0; p < m->numPats; p++)
			free(pats[p]);
	}
	if (used != NULL)
	{
		int smps = WriteSampleWavs(ctx->outPath, used, 1);
		fx = WriteSampleWavs(ctx->outPath, used, 0);
		printf("%d module sample(s) written to samples, %d sample(s) no module plays to fx\n", smps, fx);
	}

	for (i = 0; i < numMods; i++)
		FreeModule(&mods[i]);
	free(used);
	free(smpOfs);
	free(insOfs);
	free(mods);
	return done > 0 || fx > 0 ? 1 : 0;
}
