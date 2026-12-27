/*Engine Software*/
/*Engine Software's sound engine (Mr. Nutz, Ty the Tasmanian Tiger 2 and about 120 other games): an XM
  player with sound effects on one software mixer, signed 8-bit output.

  The games' music is XM modules converted to a packed form (Will's research notes,
  engsoft-technical-reference.md). All songs of a game share one bank:
  - Bank: u8 0x21, 0x01 (never read), u8 instruments, u8 songs, u32 song offsets (from the bank), the
    instruments back to back, a pool of rows, then the songs back to back.
  - Instrument (0x7C bytes, then its signed 8-bit sample, padded to a word): u32 length, loop start,
    loop length (0 = one-shot), u8 volume 0-64, panning 0-255, s8 finetune, s8 relative note, u16
    fade-out, u16 0, then the volume and panning envelopes {u8 points, sustain, loop start, loop end
    (255 = none), 12 x {u16 x, u16 y}}. One sample per instrument, no keymap.
  - Song: u8 channels, orders, restart, patterns, speed, BPM, 0, 0; the order list padded to a word;
    then the patterns {u16 rows, u16 0, u32 row offset [rows]} (0 = an empty row).
  - Row: 5 presence bits per channel (note, instrument, volume column, effect, parameter), MSB first,
    packed over all channels, then one byte for every bit set. Notes, volume column and effects have
    XM's own numbers (note 97 = key off, effects 00-23 = 0-Z), so nothing needs translating.
  - Sound effects: {u32 offset, length, rate in Hz} per effect, then the signed 8-bit samples back to
    back; the first offset / 12 is the count. In most games the bank follows the music bank.
  Rows are shared between songs; identical rows are stored once.
  An early layout (Scrabble) has the bank tag 0x01, 0x01, instrument headers of 0x10 bytes (up to the
  relative note: no envelopes or fade-out), unpacked patterns {u32 rows, rows x channels x 5 bytes}
  and no row pool, and sound effect entries of {u32 offset, u16 length, u16 rate} (count = first
  offset / 8).

  Each song is converted back to the XM it was made from: events, envelopes, fade-out and samples
  as stored. There are no names in the data: songs are numbered in ROM order (song1, song2...).
  Every sample is also written as a WAV file: "samples" for the instruments the songs play, "fx" for
  the rest (the sound effects and unused instruments).

  Pop Idol and its two versions also sing: each song has two "CCSF" files of phrases (the game plays
  one of them), named in its song table {u32 number, 5 pointers, CCSF 1, CCSF 2}. A CCSF file is
  "CCSF", 14 bytes, u32 phrases at 0x12, then {u32 offset, u32 length} per phrase; the phrases'
  data follows the table. Each phrase is LZ-packed unsigned 8-bit PCM: a u16 word 0 is followed by 32
  literal bytes (also stored in a 4 KB window at the output position), any other word copies
  (w & 7) + 5 bytes from window position w >> 3 (the copy is not stored back). They play at the
  10512 Hz mix rate. Each phrase is written as a WAV in "vocals" (from the game's decoder at
  0x08028BB8 in Pop Idol).

  The banks are found by their structure: no address is needed in the gamelist. Written from Will's
  notes; no code of the player is used.*/
#include "pch.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "Engine.h"

typedef struct
{
	unsigned long ofs;			/*the bank*/
	int numIns, numSongs;
	unsigned long insOfs[256];	/*each instrument's header (its sample follows)*/
	unsigned long pool;			/*the row pool: from here to the first song*/
	unsigned long first;		/*the first song (offset from the bank)*/
	unsigned long end;			/*after the last song*/
	unsigned long insSize;		/*instrument header size: ENGINE_INS_SIZE, or ENGINE_OLD_INS_SIZE*/
	int unpacked;				/*the early layout: patterns hold their cells, no row pool*/
} EsBank;

typedef struct
{
	unsigned char note, ins, vol, fx, prm;
} EsCell;

/*One sample to write as a WAV (instruments and sound effects)*/
typedef struct
{
	unsigned long ofs, len, rate, loopStart, loopLen;
	int used;
} EsWav;

static unsigned char* rom;
static int drvVers;
static unsigned long regStart, regEnd;
static EsWav* wavs;
static int numWavs, capWavs;

static unsigned long R32(unsigned long o) { return ReadLE32(&rom[o]); }
static unsigned int R16(unsigned long o) { return ReadLE16(&rom[o]); }

/*Add a sample (once per data address); returns its index*/
static int AddWav(unsigned long ofs, unsigned long len, unsigned long rate, unsigned long ls, unsigned long ll, int used)
{
	int i;
	if (len == 0 || ofs >= regEnd)
		return -1;
	if (ofs + len > regEnd)
		len = regEnd - ofs;
	for (i = 0; i < numWavs; i++)
		if (wavs[i].ofs == ofs)
		{
			wavs[i].used |= used;
			return i;
		}
	if (numWavs == capWavs)
	{
		int cap = capWavs ? capWavs * 2 : 256;
		EsWav* n = (EsWav*)realloc(wavs, sizeof(EsWav) * (size_t)cap);
		if (n == NULL)
			return -1;
		wavs = n;
		capWavs = cap;
	}
	if (ll > 0 && ls + ll > len)
		ll = ls < len ? len - ls : 0;
	wavs[numWavs].ofs = ofs;
	wavs[numWavs].len = len;
	wavs[numWavs].rate = rate;
	wavs[numWavs].loopStart = ll ? ls : 0;
	wavs[numWavs].loopLen = ll;
	wavs[numWavs].used = used;
	return numWavs++;
}

/*Effect bytes 00-23 are XM's effects 0-Z; the player hands the rest to the game*/
static void SetEventMap(void)
{
	int c;
	memset(EventMap, 0, sizeof(EventMap));
	for (c = 0x00; c <= 0x23; c++)
		EventMap[c] = ENGINE_EVENT_XM;
}

/* ------------------------------------------------------------------------- */
/* Finding the data                                                          */
/* ------------------------------------------------------------------------- */

/*The sine table (64 x s16, +-255) the vibrato uses; the frequency table follows it*/
static const unsigned char sineHead[16] = { 0x00, 0x00, 0x18, 0x00, 0x31, 0x00, 0x4A, 0x00, 0x61, 0x00, 0x78, 0x00, 0x8D, 0x00, 0xA1, 0x00 };

/*Ty 2's build continues the 10835 u16 frequencies with u32 ones from 65536 Hz up; other builds have
  u32 entries throughout*/
static int FindVersion(void)
{
	unsigned long o, t;
	for (o = regStart; o + 128 + 21670 + 8 <= regEnd; o += 2)
	{
		if (memcmp(&rom[o], sineHead, sizeof(sineHead)) != 0 || R16(o + 128) != 0x1ED)
			continue;
		if (R32(o + 128) == 0x1ED)
			return ENGINE_VER_3;
		t = (o + 128 + 10835 * 2 + 3) & ~3UL;
		return R32(t) >= 65530 && R32(t) <= 66000 ? ENGINE_VER_2 : ENGINE_VER_1;
	}
	return ENGINE_VER_UNKNOWN;
}

/*A song and its patterns; returns where it ends, or 0 if it is not one. Patterns with 0 rows occur
  (the player plays one row of them)*/
static unsigned long SongOk(const EsBank* b, unsigned long q)
{
	unsigned long p;
	int nch, orders, pats, i, k;
	if (q + 8 > regEnd)
		return 0;
	nch = rom[q];
	orders = rom[q + 1];
	pats = rom[q + 3];
	if (nch < 1 || nch > 32 || orders < 1 || pats < 1 || rom[q + 4] > 31 || rom[q + 5] < 32)
		return 0;
	if (q + 8 + (unsigned long)orders > regEnd)
		return 0;
	for (i = 0; i < orders; i++)
		if (rom[q + 8 + i] >= pats)
			return 0;
	p = q + 8 + (((unsigned long)orders + 3) & ~3UL);
	for (k = 0; k < pats; k++)
	{
		unsigned int rows;
		if (p + 4 > regEnd)
			return 0;
		if (b->unpacked)
		{
			unsigned long sz = R32(p) * 5UL * nch;
			if (R32(p) > 256 || p + 4 + sz > regEnd)
				return 0;
			p += 4 + sz;
			continue;
		}
		rows = R16(p);
		if (rows > 256 || p + 4 + rows * 4UL > regEnd)
			return 0;
		for (i = 0; i < (int)rows; i++)
		{
			unsigned long r = R32(p + 4 + i * 4UL);
			if (r != 0 && (r < b->pool - b->ofs || r >= b->first))
				return 0;
		}
		p += 4 + rows * 4UL;
	}
	return p;
}

/*A music bank at o: the instruments chain up to the row pool, every song is valid and each one starts
  where the one before ends (or a little after: some games pad them)*/
static int BankOk(unsigned long o, EsBank* b, int early)
{
	unsigned long f, p, prev = 0, hs = early ? ENGINE_OLD_INS_SIZE : ENGINE_INS_SIZE;
	int i;
	if (o + 8 > regEnd || (o & 3))
		return 0;
	if (early && (rom[o] != 1 || rom[o + 1] != 1))
		return 0;
	b->ofs = o;
	b->insSize = hs;
	b->unpacked = early;
	b->numIns = rom[o + 2];
	b->numSongs = rom[o + 3];
	if (b->numIns < 1 || b->numSongs < 1 || b->numSongs > 128)
		return 0;
	f = R32(o + 4);
	if ((f & 3) || f < 4 + 4UL * b->numSongs + hs || o + f >= regEnd)
		return 0;
	for (i = 0; i < b->numSongs; i++)
	{
		unsigned long x = R32(o + 4 + i * 4UL);
		if ((x & 3) || x <= prev || o + x + 12 > regEnd)
			return 0;
		prev = x;
	}
	p = o + 4 + 4UL * b->numSongs;
	for (i = 0; i < b->numIns; i++)
	{
		unsigned long l, ls, ll;
		if (p + hs > o + f)
			return 0;
		l = R32(p);
		ls = R32(p + 4);
		ll = R32(p + 8);
		if (l > 0x100000 || rom[p + 12] > 64 || (!early && (rom[p + 0x14] > 12 || rom[p + 0x48] > 12)))
			return 0;
		if (ll > 0x100000 || (ll != 0 && ls > 0x100000))	/*one-shots may keep any loop start; some loops run past the end*/
			return 0;
		b->insOfs[i] = p;
		p += (hs + l + 3) & ~3UL;
	}
	if (p > o + f || (early && p != o + f))	/*the early layout has no row pool*/
		return 0;
	b->pool = p;
	b->first = f;
	for (i = 0; i < b->numSongs; i++)
	{
		unsigned long q = o + R32(o + 4 + i * 4UL), e = SongOk(b, q);
		if (e == 0)
			return 0;
		if (i + 1 < b->numSongs)
		{
			unsigned long n = o + R32(o + 8 + i * 4UL);
			if (e > n || n - e > 0x400)
				return 0;
		}
		b->end = e;
	}
	return 1;
}

/*Sound effect entry i of the bank at o: offset, length and rate (the early layout packs the last two
  in u16s)*/
static void SfxEntry(unsigned long o, unsigned long i, int early, unsigned long* a, unsigned long* l, unsigned long* r)
{
	if (early)
	{
		*a = R32(o + i * 8);
		*l = R16(o + i * 8 + 4);
		*r = R16(o + i * 8 + 6);
	}
	else
	{
		*a = R32(o + i * 12);
		*l = R32(o + i * 12 + 4);
		*r = R32(o + i * 12 + 8);
	}
}

/*A sound effect bank at o: {offset, length, rate} entries whose samples follow back to back (a few
  bytes of padding allowed). Returns the number of effects, 0 if it is not one*/
static int SfxBankOk(unsigned long o, int early)
{
	unsigned long f, n, i, prevEnd = 0, es = early ? 8 : 12;
	if (o + es > regEnd)
		return 0;
	f = R32(o);
	if (f % es || f < es || f > es * 1024 || o + f > regEnd)
		return 0;
	n = f / es;
	for (i = 0; i < n; i++)
	{
		unsigned long a, l, r;
		SfxEntry(o, i, early, &a, &l, &r);
		if (l == 0 || r < 1000 || r > 65535 || o + a + l > regEnd || o + a + l < o + a)
			return 0;
		if (i == 0 ? a != f : a < prevEnd || a - prevEnd > 3)
			return 0;
		prevEnd = a + l;
	}
	return (int)n;
}

/* ------------------------------------------------------------------------- */
/* Rows                                                                      */
/* ------------------------------------------------------------------------- */

/*One row (offset ofs in the pool; 0 = empty) of nch channels*/
static void ReadRow(const EsBank* b, unsigned long ofs, int nch, EsCell* cells)
{
	unsigned long p, q;
	int c, f, bit = 0;
	memset(cells, 0, sizeof(EsCell) * (size_t)nch);
	if (ofs == 0)
		return;
	p = b->ofs + ofs;
	q = p + ((5UL * nch + 7) >> 3);
	for (c = 0; c < nch; c++)
	{
		unsigned char v[5] = { 0 };
		for (f = 0; f < 5; f++, bit++)
		{
			if (p + (bit >> 3) >= regEnd)
				return;
			if (rom[p + (bit >> 3)] & (0x80 >> (bit & 7)))
			{
				if (q >= regEnd)
					return;
				v[f] = rom[q++];
			}
		}
		cells[c].note = v[0];
		cells[c].ins = v[1];
		cells[c].vol = v[2];
		cells[c].fx = v[3];
		cells[c].prm = v[4];
	}
}

/*Row r of the pattern at p (its header)*/
static void PatRow(const EsBank* b, unsigned long p, int r, int nch, EsCell* cells)
{
	unsigned long a;
	int c;
	if (!b->unpacked)
	{
		ReadRow(b, R32(p + 4 + r * 4UL), nch, cells);
		return;
	}
	a = p + 4 + (unsigned long)r * nch * 5;
	for (c = 0; c < nch; c++, a += 5)
	{
		cells[c].note = rom[a];
		cells[c].ins = rom[a + 1];
		cells[c].vol = rom[a + 2];
		cells[c].fx = rom[a + 3];
		cells[c].prm = rom[a + 4];
	}
}

static unsigned int PatRows(const EsBank* b, unsigned long p) { return b->unpacked ? (unsigned int)R32(p) : R16(p); }

/*The size of the pattern at p*/
static unsigned long PatSize(const EsBank* b, unsigned long p, int nch)
{
	return 4 + PatRows(b, p) * (b->unpacked ? 5UL * nch : 4UL);
}

/* ------------------------------------------------------------------------- */
/* Writing                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct
{
	unsigned char* d;
	size_t len, cap;
	int fail;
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
		{
			b->fail = 1;
			return;
		}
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

static int SaveBuf(const char* path, Buf* b)
{
	FILE* f;
	int ok;
	if (b->fail || b->d == NULL)
		return 0;
	f = OpenOutFile(path);
	if (f == NULL)
	{
		printf("ERROR: Unable to write to file %s!\n", path);
		return 0;
	}
	ok = fwrite(b->d, 1, b->len, f) == b->len;
	fclose(f);
	return ok;
}

/*The C-4 rate of an instrument: 8363 Hz moved by its relative note and finetune (1/128 semitone)*/
static unsigned long InsRate(unsigned long h)
{
	int rel = (signed char)rom[h + 15], fine = (signed char)rom[h + 14];
	return (unsigned long)(8363.0 * pow(2.0, (rel * 128 + fine) / 1536.0) + 0.5);
}

/*An envelope as XM stores it: 12 points, then (from the caller) counts, sustain, loop and type*/
static void PutEnvPoints(Buf* b, unsigned long e)
{
	int i;
	for (i = 0; i < 12; i++)
	{
		Put16(b, R16(e + 4 + i * 4UL));
		Put16(b, R16(e + 6 + i * 4UL));
	}
}

static unsigned int EnvType(unsigned long e)
{
	if (rom[e] == 0)
		return 0;
	return 1 | (rom[e + 1] != 255 ? 2 : 0) | (rom[e + 2] != 255 ? 4 : 0);
}

static unsigned int EnvByte(unsigned long e, int i) { return rom[e + i] == 255 ? 0 : rom[e + i]; }

/*Song n of bank b as an XM; marks the instruments it plays in used[] (1-based)*/
static int WriteXM(const char* path, const char* title, const EsBank* b, int n, unsigned char* used, int* highNotes)
{
	unsigned long q = b->ofs + R32(b->ofs + 4 + n * 4UL), p;
	int nch = rom[q], orders = rom[q + 1], restart = rom[q + 2], pats = rom[q + 3];
	int xch = (nch + 1) & ~1, numIns = 0, i, k, r, c, ok;
	unsigned char chIns[32];
	EsCell* cells = (EsCell*)malloc(sizeof(EsCell) * (size_t)nch);
	Buf o = { 0 };

	if (cells == NULL)
		return 0;
	memset(used, 0, 256);
	memset(chIns, 0, sizeof(chIns));
	/*the instruments played: XM keeps their numbers, up to the highest one*/
	p = q + 8 + (((unsigned long)orders + 3) & ~3UL);
	for (k = 0; k < pats; k++)
	{
		unsigned int rows = PatRows(b, p);
		for (r = 0; r < (int)rows; r++)
		{
			PatRow(b, p, r, nch, cells);
			for (c = 0; c < nch; c++)
			{
				if (cells[c].ins)
				{
					used[cells[c].ins] = 1;
					chIns[c] = cells[c].ins;
				}
				/*the pitch index is (note + relative note) x 128 + finetune*/
				if (cells[c].note && cells[c].note < 97 && chIns[c] && chIns[c] <= b->numIns &&
					cells[c].note + (signed char)rom[b->insOfs[chIns[c] - 1] + 15] > 84)
					(*highNotes)++;
			}
		}
		p += PatSize(b, p, nch);
	}
	for (i = 1; i <= b->numIns; i++)
		if (used[i])
			numIns = i;

	Put(&o, "Extended Module: ", 17);
	PutStr(&o, title, 20);
	Put8(&o, 0x1A);
	PutStr(&o, "GBA2MID", 20);
	Put16(&o, 0x0104);
	Put32(&o, 276);
	Put16(&o, (unsigned int)orders);
	Put16(&o, (unsigned int)restart);
	Put16(&o, (unsigned int)xch);
	Put16(&o, (unsigned int)pats);
	Put16(&o, (unsigned int)numIns);
	Put16(&o, 1);				/*linear frequencies*/
	Put16(&o, rom[q + 4]);
	Put16(&o, rom[q + 5]);
	for (i = 0; i < 256; i++)
		Put8(&o, i < orders ? rom[q + 8 + i] : 0);

	p = q + 8 + (((unsigned long)orders + 3) & ~3UL);
	for (k = 0; k < pats; k++)
	{
		unsigned int rows = PatRows(b, p);
		size_t sizePos;
		Put32(&o, 9);
		Put8(&o, 0);
		Put16(&o, rows ? rows : 1);	/*a pattern of 0 rows plays one row*/
		sizePos = o.len;
		Put16(&o, 0);
		for (r = 0; r < (int)(rows ? rows : 1); r++)
		{
			if (rows)
				PatRow(b, p, r, nch, cells);
			else
				memset(cells, 0, sizeof(EsCell) * (size_t)nch);
			for (c = 0; c < xch; c++)
			{
				EsCell x = { 0 };
				unsigned char f = 0x80;
				if (c < nch)
					x = cells[c];
				switch (EventMap[x.fx])
				{
				case ENGINE_EVENT_XM:
					break;
				default:
					x.fx = x.prm = 0;
					break;
				}
				if (x.ins > b->numIns)
					x.ins = 0;
				if (x.note) f |= 1;
				if (x.ins) f |= 2;
				if (x.vol) f |= 4;
				if (x.fx) f |= 8;
				if (x.prm) f |= 16;
				Put8(&o, f);
				if (x.note) Put8(&o, x.note);
				if (x.ins) Put8(&o, x.ins);
				if (x.vol) Put8(&o, x.vol);
				if (x.fx) Put8(&o, x.fx);
				if (x.prm) Put8(&o, x.prm);
			}
		}
		if (!o.fail)
			WriteLE16(&o.d[sizePos], (unsigned int)(o.len - sizePos - 2));
		p += PatSize(b, p, nch);
	}

	for (i = 1; i <= numIns; i++)
	{
		char nm[32];
		unsigned long h = i <= b->numIns ? b->insOfs[i - 1] : 0, len = 0, ls, ll, d, j;
		unsigned long ve, pe;
		signed char prev = 0;
		if (h)
			len = R32(h);
		snprintf(nm, sizeof(nm), "Instrument %d", i);
		if (!used[i] || len == 0 || h + b->insSize + len > regEnd)
		{
			Put32(&o, 29);
			PutStr(&o, nm, 22);
			Put8(&o, 0);
			Put16(&o, 0);
			continue;
		}
		ls = R32(h + 4);
		ll = R32(h + 8);
		ve = h + 0x14;
		pe = h + 0x48;
		Put32(&o, 263);
		PutStr(&o, nm, 22);
		Put8(&o, 0);
		Put16(&o, 1);
		Put32(&o, 40);
		Put(&o, NULL, 96);			/*every note plays the one sample*/
		if (b->unpacked)			/*the early layout has no envelopes or fade-out*/
			Put(&o, NULL, 96 + 10 + 4 + 2);
		else
		{
			PutEnvPoints(&o, ve);
			PutEnvPoints(&o, pe);
			Put8(&o, rom[ve]);
			Put8(&o, rom[pe]);
			Put8(&o, EnvByte(ve, 1));
			Put8(&o, EnvByte(ve, 2));
			Put8(&o, EnvByte(ve, 3));
			Put8(&o, EnvByte(pe, 1));
			Put8(&o, EnvByte(pe, 2));
			Put8(&o, EnvByte(pe, 3));
			Put8(&o, EnvType(ve));
			Put8(&o, EnvType(pe));
			Put(&o, NULL, 4);		/*auto-vibrato is not stored*/
			Put16(&o, R16(h + 16));	/*fade-out*/
		}
		Put(&o, NULL, 22);
		if (ll == 0 || ls >= len)
			ls = ll = 0;
		else if (ls + ll > len)
			ll = len - ls;
		Put32(&o, len);
		Put32(&o, ls);
		Put32(&o, ll);
		Put8(&o, rom[h + 12]);
		Put8(&o, rom[h + 14]);
		Put8(&o, ll ? 1 : 0);
		Put8(&o, rom[h + 13]);
		Put8(&o, rom[h + 15]);
		Put8(&o, 0);
		d = h + b->insSize;
		snprintf(nm, sizeof(nm), "sample_%08lX", OfsToPtr(d));
		PutStr(&o, nm, 22);
		for (j = 0; j < len; j++)
		{
			signed char v = (signed char)rom[d + j];
			Put8(&o, (unsigned char)(v - prev));
			prev = v;
		}
		AddWav(d, len, InsRate(h), ls, ll, 1);
	}

	ok = SaveBuf(path, &o);
	free(o.d);
	free(cells);
	return ok;
}

/*The samples as WAV files: those the songs play (folder "samples"), or the rest ("fx")*/
static int WriteWavs(const char* outPath, int wantUsed)
{
	const char* folder = wantUsed ? "samples" : "fx";
	char path[1200];
	int i, n = 0;
	for (i = 0; i < numWavs; i++)
	{
		const EsWav* w = &wavs[i];
		unsigned char* buf;
		unsigned long j;
		if ((w->used != 0) != (wantUsed != 0))
			continue;
		buf = (unsigned char*)malloc(w->len);
		if (buf == NULL)
			continue;
		for (j = 0; j < w->len; j++)
			buf[j] = rom[w->ofs + j] ^ 0x80;
		if (n == 0)
		{
			snprintf(path, sizeof(path), "%s/%s", outPath, folder);
			_mkdir(path);
		}
		snprintf(path, sizeof(path), "%s/%s/sample_%08lX.wav", outPath, folder, OfsToPtr(w->ofs));
		if (WriteWAV8(path, buf, w->len, w->rate, w->loopLen != 0, w->loopStart, w->loopStart + w->loopLen - 1))
			n++;
		free(buf);
	}
	return n;
}

/* ------------------------------------------------------------------------- */
/* The handler                                                               */
/* ------------------------------------------------------------------------- */

/*A cart with several games: each game starts on a 1 MiB boundary with its own copy of the cart
  header's logo. The game parts take those regions in order, so that each part only converts its own
  game's banks (the last part keeps the rest of the ROM)*/
/*A CCSF file of sung phrases at o: returns the phrase count, 0 if it is not one*/
static unsigned long CcsfOk(unsigned long o, unsigned long romLen)
{
	unsigned long n, k, data;
	if (o + ENGINE_CCSF_HEADER > romLen || memcmp(&rom[o], "CCSF", 4) != 0)
		return 0;
	n = R32(o + 0x12);
	data = o + ENGINE_CCSF_HEADER + 8 * n;
	if (n == 0 || n > 256 || data > romLen)
		return 0;
	for (k = 0; k < n; k++)
		if (data + R32(o + ENGINE_CCSF_HEADER + 8 * k) >= romLen || R32(o + ENGINE_CCSF_HEADER + 8 * k + 4) > 0x400000)
			return 0;
	return n;
}

/*Unpacks phrase k of the CCSF file at o into out (its length bytes); returns 0 if it runs off the ROM*/
static int CcsfPhrase(unsigned long o, unsigned long k, unsigned long romLen, unsigned char* out)
{
	static unsigned char ring[ENGINE_CCSF_RING];
	unsigned long n = R32(o + 0x12), len = R32(o + ENGINE_CCSF_HEADER + 8 * k + 4), done = 0, i;
	unsigned long p = o + ENGINE_CCSF_HEADER + 8 * n + R32(o + ENGINE_CCSF_HEADER + 8 * k);
	memset(ring, 0, sizeof(ring));
	while (done < len)
	{
		unsigned int w;
		if (p + 2 > romLen)
			return 0;
		w = R16(p);
		p += 2;
		if (w == 0)
		{
			if (p + 32 > romLen)
				return 0;
			for (i = 0; i < 32; i++, p++)
			{
				ring[(done + i) & (ENGINE_CCSF_RING - 1)] = rom[p];
				if (done + i < len)
					out[done + i] = rom[p];
			}
			done += 32;
		}
		else
		{
			unsigned long l = (w & 7) + 5, s = w >> 3;
			for (i = 0; i < l && done + i < len; i++)
				out[done + i] = ring[(s + i) & (ENGINE_CCSF_RING - 1)];
			done += l;
		}
	}
	return 1;
}

/*Writes the phrases of every CCSF file: "vocals/songNN_V" in the order of the song table that names
  them (V = 1 or 2), or "vocals/ccsf_ADDRESS" for files no table names. Returns the WAVs written.*/
static int WriteVocals(const char* outPath, unsigned long romLen, int* numFiles)
{
	unsigned long files[ENGINE_MAX_CCSF], o, k;
	int song[ENGINE_MAX_CCSF], voice[ENGINE_MAX_CCSF], num = 0, i, wavsOut = 0, songs = 0;
	char path[1200];
	for (o = 0; o + ENGINE_CCSF_HEADER <= romLen && num < ENGINE_MAX_CCSF; o += 2)
		if (rom[o] == 'C' && CcsfOk(o, romLen))
		{
			song[num] = voice[num] = 0;
			files[num++] = o;
		}
	*numFiles = num;
	if (num == 0)
		return 0;
	/*the song table: 8 words per song, the last two pointing to CCSF files*/
	for (o = 0; o + 32 <= romLen; o += 4)
	{
		int a = -1, b = -1;
		unsigned long pa = R32(o + 24), pb = R32(o + 28);
		if ((pa >> 24) != 0x08 || (pb >> 24) != 0x08)
			continue;
		for (i = 0; i < num; i++)
		{
			if (OfsToPtr(files[i]) == pa)
				a = i;
			if (OfsToPtr(files[i]) == pb)
				b = i;
		}
		if (a < 0 || b < 0 || song[a] || song[b])
			continue;
		songs++;
		song[a] = song[b] = songs;
		voice[a] = 1;
		voice[b] = 2;
		o += 28;
	}
	snprintf(path, sizeof(path), "%s/vocals", outPath);
	_mkdir(path);
	printf("Vocals: %d CCSF file(s)%s\n", num, songs ? ", named by the song table" : "");
	for (i = 0; i < num; i++)
	{
		unsigned long n = CcsfOk(files[i], romLen);
		int ok = 0;
		if (song[i])
			snprintf(path, sizeof(path), "%s/vocals/song%02d_%d", outPath, song[i], voice[i]);
		else
			snprintf(path, sizeof(path), "%s/vocals/ccsf_%08lX", outPath, OfsToPtr(files[i]));
		_mkdir(path);
		for (k = 0; k < n; k++)
		{
			unsigned long len = R32(files[i] + ENGINE_CCSF_HEADER + 8 * k + 4);
			unsigned char* buf = (unsigned char*)malloc(len ? len : 1);
			char wav[1300];
			if (buf == NULL)
				continue;
			snprintf(wav, sizeof(wav), "%s/sample_%08lX.wav", path,
				OfsToPtr(files[i] + ENGINE_CCSF_HEADER + 8 * n + R32(files[i] + ENGINE_CCSF_HEADER + 8 * k)));
			if (len && CcsfPhrase(files[i], k, romLen, buf) && WriteWAV8(wav, buf, len, ENGINE_VOCAL_RATE, 0, 0, 0))
				ok++;
			free(buf);
		}
		wavsOut += ok;
		if (song[i])
			printf("  Song %d, vocals %d (0x%08lX): %d of %lu phrase(s)\n", song[i], voice[i], OfsToPtr(files[i]), ok, n);
		else
			printf("  CCSF file at 0x%08lX: %d of %lu phrase(s)\n", OfsToPtr(files[i]), ok, n);
	}
	return wavsOut;
}

static void CartRegion(const ConvContext* ctx)
{
	unsigned long starts[32], o;
	int numStarts = 1, numCarts = 0, idx = -1;
	size_t k;
	for (k = 0; k < ctx->rom->numParts; k++)
	{
		if (ctx->rom->parts[k].type == PART_MULTIBOOT)
			continue;
		if (&ctx->rom->parts[k] == ctx->part)
			idx = numCarts;
		numCarts++;
	}
	if (numCarts < 2 || idx < 0 || ctx->romSize < 0x200000)
		return;
	starts[0] = 0;
	for (o = 0x100000; o + 0xA0 <= ctx->romSize && numStarts < 32; o += 0x100000)
		if (memcmp(&rom[o + 4], &rom[4], 0x9C) == 0)
			starts[numStarts++] = o;
	if (numStarts < 2 || idx >= numStarts)
		return;
	regStart = starts[idx];
	if (idx + 1 < numCarts)
		regEnd = starts[idx + 1];
}

static int InBanks(const EsBank* banks, int numBanks, unsigned long o)
{
	int i;
	for (i = 0; i < numBanks; i++)
		if (o >= banks[i].ofs && o < banks[i].end)
			return 1;
	return 0;
}

int EngineSoftProc(const ConvContext* ctx)
{
	EsBank* banks;
	int numBanks = 0, i, n, done = 0, song = 0, smps, fx, sfxBanks = 0, sfxCount = 0, highNotes = 0, vocals, ccsf = 0;
	unsigned char used[256];
	unsigned long o;
	size_t k;

	rom = ctx->romData;
	regStart = ctx->part->hasFileOfs ? ctx->part->fileOfs : 0;
	regEnd = ctx->romSize;
	if (!ctx->part->hasFileOfs)
		CartRegion(ctx);
	for (k = 0; k < ctx->rom->numParts; k++)
	{
		const GLPart* p = &ctx->rom->parts[k];
		if (p->hasFileOfs && p->fileOfs > regStart && p->fileOfs < regEnd)
			regEnd = p->fileOfs;
	}
	wavs = NULL;
	numWavs = capWavs = 0;
	SetEventMap();

	banks = (EsBank*)calloc(ENGINE_MAX_BANKS, sizeof(EsBank));
	if (banks == NULL)
		return -1;
	drvVers = FindVersion();
	for (o = (regStart + 3) & ~3UL; o + 16 <= regEnd && numBanks < ENGINE_MAX_BANKS; o += 4)
		if (rom[o + 2] && rom[o + 3] && rom[o + 3] <= 128 &&
			(BankOk(o, &banks[numBanks], 0) || BankOk(o, &banks[numBanks], 1)))
		{
			o = banks[numBanks].end - 4;		/*a bank holds no other bank*/
			o &= ~3UL;
			numBanks++;
		}
	printf("Engine Software%s, %d music bank(s)\n", drvVers == ENGINE_VER_1 ? " (16-bit frequency table, as in Mr. Nutz)" :
		drvVers == ENGINE_VER_2 ? " (extended frequency table, as in Ty 2)" : drvVers == ENGINE_VER_3 ? " (32-bit frequency table)" : "", numBanks);

	for (i = 0; i < numBanks; i++)
	{
		const EsBank* b = &banks[i];
		printf("Music bank at 0x%08lX: %d instrument(s), %d song(s)%s\n", OfsToPtr(b->ofs), b->numIns, b->numSongs,
			b->unpacked ? " (early layout)" : "");
		for (n = 0; n < b->numSongs; n++)
		{
			char path[1200], title[32];
			unsigned long q = b->ofs + R32(b->ofs + 4 + n * 4UL);
			int ok;
			song++;
			snprintf(title, sizeof(title), "Song %d", song);
			snprintf(path, sizeof(path), "%s/song%d.xm", ctx->outPath, song);
			ok = WriteXM(path, title, b, n, used, &highNotes);
			printf("  %s (0x%08lX): %d channels, %d orders, %d patterns, speed %d, BPM %d%s\n", title, OfsToPtr(q),
				rom[q], rom[q + 1], rom[q + 3], rom[q + 4], rom[q + 5], ok ? "" : " - FAILED");
			if (ok)
				done++;
		}
		/*instruments no song plays go to fx*/
		for (n = 0; n < b->numIns; n++)
		{
			unsigned long h = b->insOfs[n], len = R32(h);
			if (len && h + b->insSize + len <= regEnd)
				AddWav(h + b->insSize, len, InsRate(h), R32(h + 4), R32(h + 8), 0);
		}
	}
	if (highNotes && drvVers == ENGINE_VER_1)
		printf("  WARNING: %d note(s) past the end of this build's frequency table (the game plays them out of tune)\n", highNotes);

	/*sound effect banks: any with two or more effects, or one right after a music bank*/
	for (o = (regStart + 3) & ~3UL; o + 12 <= regEnd; o += 4)
	{
		int c, after = 0, early = 0;
		unsigned long a, l, r;
		if (InBanks(banks, numBanks, o))
			continue;
		for (i = 0; i < numBanks; i++)
		{
			after |= o == ((banks[i].end + 3) & ~3UL) || o == banks[i].end;
			early |= banks[i].unpacked;
		}
		c = SfxBankOk(o, 0);
		if (c == 0 && early)
		{
			c = SfxBankOk(o, 1);
			if (c == 0)
				early = 0;
		}
		else
			early = 0;
		if (c == 0 || (c < 2 && !after))
			continue;
		printf("Sound effect bank at 0x%08lX: %d effect(s)\n", OfsToPtr(o), c);
		for (n = 0; n < c; n++)
		{
			SfxEntry(o, (unsigned long)n, early, &a, &l, &r);
			AddWav(o + a, l, r, 0, 0, 0);
		}
		sfxBanks++;
		sfxCount += c;
		SfxEntry(o, (unsigned long)c - 1, early, &a, &l, &r);
		o += a + l - 4;
		o &= ~3UL;
	}

	if (numBanks == 0 && sfxBanks == 0)
	{
		printf("ERROR: no Engine Software music or sound effect bank found!\n");
		free(banks);
		free(wavs);
		wavs = NULL;
		return -1;
	}
	smps = WriteWavs(ctx->outPath, 1);
	fx = WriteWavs(ctx->outPath, 0);
	vocals = WriteVocals(ctx->outPath, ctx->romSize, &ccsf);
	printf("%d instrument sample(s) written to samples, %d other sample(s) to fx", smps, fx);
	if (ccsf)
		printf(", %d vocal phrase(s) to vocals", vocals);
	printf("\n");

	free(wavs);
	wavs = NULL;
	free(banks);
	return done > 0 || fx > 0 || vocals > 0 ? 1 : 0;
}
