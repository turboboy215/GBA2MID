/*RADriver (by Full Fat)*/
/*Full Fat's sound driver, "RA Driver" (Punch King, Aggressive Inline, Monopoly, Pac-Man World 1-2,
  Ms. Pac-Man: Maze Madness, Need for Speed: Underground and about 25 other games): a software mixer
  on DirectSound A with up to 16 voices, signed 8-bit PCM samples, OKI ADPCM music blocks, and a
  MIDI-derived sequencer (Will's research notes, radriver-technical-reference.md).

  - Sound bank (16 bytes): u32 songs, u32 samples, ptr song table (8 bytes a song: {ptr start, ptr loop
    point}), ptr sample table (pointers). Banks without songs point both tables at the same place.
  - Sample: u8 type (0 = 4-bit ADPCM, 1 = 8-bit signed PCM), 3 x 0, u32 length in bytes, u32 loop
    start (0 = one-shot; the loop runs to the end), u32 0, then the data. The rate is not stored: key
    60 plays a PCM sample at 11025 Hz in every build. ADPCM is not resampled: it plays at the mix rate
    the game passes to the driver's init (8000-22050 Hz).
  - Song: a byte stream. 00-7F hh = wait (15-bit big-endian ticks); 8c kk vv note off; 9c kk vv note
    on (vv = volume 0-255; ignored if the key is already held on the channel or 4 notes are); Cc pp
    program = bank sample pp; Dc xx and B1 xx skipped; B0 loop; B2 tttttttt tempo (big-endian 16.16
    ticks per frame); B3 end marker; the other status bytes have no operands. 16 channels, no
    volume, pan, envelope or pitch bend. A note off cuts the sample.
  - Streamed music: a table of {ptr block table, ptr order list} pairs; the order list is s16 block
    indices ending with -1, played back to back. Each block is an ADPCM sample decoded from a reset
    state (predictor 0, step 0), high nibble first, with the driver's own 49-step tables; R2 and later
    XOR every byte with 0xEC. R2 and later loop the whole list, R1 stops at its end.

  Output: songN.mid (format 1, 120 ticks a quarter note with the tempo from the ticks per frame at
  59.73 frames a second, volumes as velocities, loop markers) and a SoundFont of the bank's samples
  (program = sample index) for the sequenced games; every bank sample as an 8-bit WAV in "samples";
  every ADPCM block as a 16-bit WAV in "blocks", and each stream as streamN.wav: its order list
  once, with a WAV loop over the section the list repeats (the content tool writes a looping
  section out many times over), or over the whole list.

  Everything is found by its structure; the mix rate is read from the game's call to the driver's
  init (or from the timer value of the later branch). Not reproduced: the voice limit, the sharp
  pitch of the n+1 mixing loop (about +9 cents), and the ADPCM pause of R2/R3 when an effect holds
  a lower voice.*/
#include "pch.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "RADriver.h"
#include "SF2.h"

#define RA_FRAME_HZ		59.7275
#define RA_DIVISION		120
#define RA_MAX_CALLS	64

typedef struct
{
	unsigned long ofs;			/*the bank*/
	unsigned long numSongs, numSamples;
	unsigned long songs, samples;	/*file offsets of the tables*/
	unsigned long rate;			/*mix rate of the game part that uses it*/
} RaBank;

typedef struct
{
	unsigned long blocks, order;	/*file offsets*/
	unsigned long rate;
	int numBlocks, numOrder;
} RaStream;

static unsigned char* rom;
static unsigned long romLen;
static int drvVers;
static const unsigned char* adpcmDiff;	/*the driver's tables: s16 diff[49][16], u8 next[49][8]*/
static const unsigned char* adpcmNext;

static unsigned long R32(unsigned long o) { return o + 4 <= romLen ? ReadLE32(&rom[o]) : 0; }
static unsigned int R16(unsigned long o) { return o + 2 <= romLen ? ReadLE16(&rom[o]) : 0; }

/*A ROM pointer at o as a file offset, or 0*/
static unsigned long Ptr(unsigned long o)
{
	unsigned long p = R32(o);
	if (!IsROMPtr(p) || ROMPtrToOfs(p) >= romLen)
		return 0;
	return ROMPtrToOfs(p);
}

static void SetEventMap(void)
{
	int i;
	for (i = 0; i < 256; i++)
		EventMap[i] = RADRIVER_EVENT_NOP;
	for (i = 0; i < 0x80; i++)
		EventMap[i] = RADRIVER_EVENT_DELTA;
	for (i = 0; i < 16; i++)
	{
		EventMap[0x80 + i] = RADRIVER_EVENT_NOTEOFF;
		EventMap[0x90 + i] = RADRIVER_EVENT_NOTEON;
		EventMap[0xC0 + i] = RADRIVER_EVENT_PROGRAM;
		EventMap[0xD0 + i] = RADRIVER_EVENT_SKIP1;
	}
	EventMap[0xB0] = RADRIVER_EVENT_LOOP;
	EventMap[0xB1] = RADRIVER_EVENT_SKIP1;
	EventMap[0xB2] = RADRIVER_EVENT_TEMPO;
	EventMap[0xB3] = RADRIVER_EVENT_END;
}

static int FindString(const char* s)
{
	size_t n = strlen(s);
	unsigned long o;
	for (o = 0; o + n <= romLen; o++)
		if (rom[o] == (unsigned char)s[0] && memcmp(&rom[o], s, n) == 0)
			return 1;
	return 0;
}

/*The build, from the driver's error strings*/
static int FindVersion(void)
{
	if (FindString("[RADriver]"))
		return RADRIVER_VER_N;
	if (FindString("Not enough EXRAM for sound tables"))
		return RADRIVER_VER_2;
	if (FindString("Not enough RAM for sound mixer"))
		return RADRIVER_VER_1;
	return RADRIVER_VER_UNKNOWN;
}

/*The ADPCM tables: the first row of diff[] is {2, 6 ... 30, -2 ... -30}; next[] follows diff[]*/
static void FindAdpcmTables(void)
{
	unsigned char row[32];
	unsigned long o;
	int m;
	for (m = 0; m < 16; m++)
		WriteLE16(&row[m * 2], (unsigned int)(m & 8 ? -(2 + 4 * (m & 7)) : 2 + 4 * m) & 0xFFFF);
	adpcmDiff = adpcmNext = NULL;
	for (o = 0; o + 1568 + 392 <= romLen; o += 2)
		if (memcmp(&rom[o], row, 32) == 0)
		{
			adpcmDiff = &rom[o];
			adpcmNext = &rom[o + 1568];
			return;
		}
}

/* ------------------------------------------------------------------------- */
/* Finding the data                                                          */
/* ------------------------------------------------------------------------- */

static int SampleOk(unsigned long o, int type)
{
	unsigned long len;
	if (o == 0 || (o & 3) || o + RADRIVER_SMP_HEADER > romLen)
		return 0;
	if (rom[o] != type || rom[o + 1] || rom[o + 2] || rom[o + 3] || R32(o + 12) != 0)
		return 0;
	len = R32(o + 4);
	return len != 0 && len <= 0x400000 && R32(o + 8) < len && o + RADRIVER_SMP_HEADER + len <= romLen;
}

/*{songs, samples, the song table right after the bank, the sample table after the songs}*/
static int BankOk(unsigned long o, RaBank* b)
{
	unsigned long n = R32(o), m = R32(o + 4), i;
	if (n > 256 || m < 1 || m > 1024)
		return 0;
	if (R32(o + 8) != OfsToPtr(o + 16) || R32(o + 12) != OfsToPtr(o + 16 + 8 * n))
		return 0;
	for (i = 0; i < n; i++)
		if (Ptr(o + 16 + 8 * i) == 0 || Ptr(o + 20 + 8 * i) == 0)
			return 0;
	for (i = 0; i < m; i++)
		if (!SampleOk(Ptr(o + 16 + 8 * n + 4 * i), RADRIVER_SMP_PCM8))
			return 0;
	b->ofs = o;
	b->numSongs = n;
	b->numSamples = m;
	b->songs = o + 16;
	b->samples = o + 16 + 8 * n;
	b->rate = 0;
	return 1;
}

/*A stream: an order list of block indices ending with -1, each index a valid ADPCM block*/
static int StreamOk(unsigned long o, RaStream* s)
{
	unsigned long bt = Ptr(o), ol = Ptr(o + 4), p;
	int n = 0, maxIdx = -1, i;
	if (bt == 0 || ol == 0 || (bt & 3) || (ol & 1))
		return 0;
	for (p = ol; ; p += 2, n++)
	{
		int v;
		if (p + 2 > romLen || n > 10000)
			return 0;
		v = (short)R16(p);
		if (v == -1)
			break;
		if (v < 0 || v > 255)
			return 0;
		if (v > maxIdx)
			maxIdx = v;
	}
	if (n == 0)
		return 0;
	for (i = 0; i <= maxIdx; i++)
		if (!SampleOk(Ptr(bt + 4UL * i), RADRIVER_SMP_ADPCM))
			return 0;
	s->blocks = bt;
	s->order = ol;
	s->numBlocks = maxIdx + 1;
	s->numOrder = n;
	s->rate = 0;
	return 1;
}

/*The mix rates the game passes to the driver's init: the init clamps its rate to 0xABEA; each call
  loads r0 with a literal, or with movs (and lsls) just before the BL*/
static int FindInitCalls(unsigned long* callAt, unsigned long* callRate)
{
	unsigned long lit, a, c;
	int n = 0;
	for (lit = 0; lit + 4 <= romLen; lit += 4)
	{
		if (R32(lit) != 0xABEA)
			continue;
		for (a = lit > 1024 ? lit - 1024 : 0; a < lit; a += 2)
		{
			unsigned int x = R16(a);
			unsigned long f;
			if ((x >> 11) != 9 || ((a + 4) & ~3UL) + (x & 0xFF) * 4UL != lit)
				continue;
			/*the function's push {..., lr}*/
			for (f = a; f + 64 > a && f > 0 && (R16(f) & 0xFF00) != 0xB500; f -= 2)
				;
			if ((R16(f) & 0xFF00) != 0xB500)
				continue;
			for (c = 0; c + 4 <= romLen && n < RA_MAX_CALLS; c += 2)
			{
				unsigned int hi = R16(c), lo = R16(c + 2);
				long off;
				unsigned long b, rate = 0;
				if ((hi >> 11) != 0x1E || (lo >> 11) != 0x1F)
					continue;
				off = (long)(((hi & 0x7FFUL) << 12) | ((lo & 0x7FFUL) << 1));
				if (off & 0x400000)
					off -= 0x800000;
				if ((long)c + 4 + off != (long)f)
					continue;
				for (b = c - 2; b + 20 > c && b > 0; b -= 2)
				{
					unsigned int y = R16(b);
					if ((y >> 8) == 0x48)
					{
						rate = R32(((b + 4) & ~3UL) + (y & 0xFF) * 4UL);
						break;
					}
					if ((y >> 8) == 0x20)
					{
						unsigned int z = R16(b + 2);
						rate = y & 0xFF;
						if ((z & 0xFFC0) == 0 || ((z >> 11) == 0 && (z & 0x3F) == 0))
							rate <<= (z >> 6) & 31;
						break;
					}
				}
				if (rate >= 4000 && rate <= 44100)
				{
					callAt[n] = c;
					callRate[n++] = rate;
				}
			}
		}
	}
	return n;
}

/*The later branch has the rate in a timer value (0x0080xxxx) instead: 2^24 / (0x10000 - reload)*/
static unsigned long FixedRate(void)
{
	static const unsigned long nominal[] = { 8000, 9000, 10000, 11025, 12000, 16000, 22050, 32000, 0 };
	unsigned long o;
	for (o = 0; o + 4 <= romLen; o += 4)
	{
		unsigned long v = R32(o), reload;
		double r;
		int i;
		if ((v >> 16) != 0x80 || (v & 0xFFFF) < 0xF000)
			continue;
		reload = 0x10000 - (v & 0xFFFF);
		r = 16777216.0 / reload;
		for (i = 0; nominal[i]; i++)
			if (fabs(r - nominal[i]) < nominal[i] * 0.002)
				return nominal[i];
	}
	return 0;
}

/*The rate of the init call nearest to a reference to the bank*/
static unsigned long BankRate(const RaBank* b, const unsigned long* callAt, const unsigned long* callRate, int numCalls)
{
	unsigned long o, best = 0xFFFFFFFF, rate = numCalls ? callRate[0] : 0, ptr = OfsToPtr(b->ofs);
	int i;
	for (o = 0; o + 4 <= romLen; o += 4)
		if (R32(o) == ptr)
			for (i = 0; i < numCalls; i++)
			{
				unsigned long d = o > callAt[i] ? o - callAt[i] : callAt[i] - o;
				if (d < best)
				{
					best = d;
					rate = callRate[i];
				}
			}
	return rate;
}

/* ------------------------------------------------------------------------- */
/* Samples                                                                   */
/* ------------------------------------------------------------------------- */

/*Some games play their effects from a table of 12-byte entries {s16 id, s16 sample, s16 ?, s16 key,
  s16 random key mask, s16 ?}, ended by an id of -1 (The Grim Adventures of Billy & Mandy plays most of
  its effects at key 55 this way). Each sample listed there gets the rate of its most used key; the rest
  keep key 60. Returns the number of samples given a key.*/
static int FindSampleKeys(const RaBank* b, unsigned char* keys)
{
	unsigned long o, q, n, r, numRows;
	int found = 0;
	memset(keys, 60, b->numSamples);
	if (b->numSamples < 4)
		return 0;
	for (o = 0; o + 12 <= romLen; o += 2)
	{
		unsigned long distinct = 0;
		unsigned char seen[1024];
		numRows = 0;
		for (q = o; q + 12 <= romLen; q += 12, numRows++)
		{
			unsigned int smp = R16(q + 2), key = R16(q + 6);
			if (R16(q) == 0xFFFF || numRows > 600)
				break;
			if (smp >= b->numSamples || key < 24 || key > 96)
			{
				numRows = 0;
				break;
			}
		}
		if (numRows < 5 || numRows > 600 || R16(q) != 0xFFFF)
			continue;
		memset(seen, 0, sizeof(seen));
		for (r = 0; r < numRows; r++)
			if (!seen[R16(o + 12 * r + 2)]++)
				distinct++;
		if (distinct < 4)
			continue;
		/*the most used key of each sample*/
		for (n = 0; n < b->numSamples; n++)
		{
			unsigned int count[128];
			int best = -1, k;
			memset(count, 0, sizeof(count));
			for (r = 0; r < numRows; r++)
				if (R16(o + 12 * r + 2) == n)
					count[R16(o + 12 * r + 6)]++;
			for (k = 0; k < 128; k++)
				if (count[k] && (best < 0 || count[k] > count[best]))
					best = k;
			if (best >= 0)
			{
				keys[n] = (unsigned char)best;
				found++;
			}
		}
		printf("Sound effect table at 0x%08lX: %lu entries, keys for %d sample(s)\n", OfsToPtr(o), numRows, found);
		return found;
	}
	return 0;
}

/*The rate a bank sample plays at for a key (key 60 = 11025 Hz)*/
static unsigned long KeyRate(int key)
{
	return (unsigned long)(RADRIVER_PCM_RATE * pow(2.0, (key - 60) / 12.0) + 0.5);
}

/*A bank sample as an 8-bit WAV*/
static int WritePcm(const char* folder, unsigned long h, unsigned long rate)
{
	char path[1200];
	unsigned long len = R32(h + 4), ls = R32(h + 8), k;
	unsigned char* d = (unsigned char*)malloc(len);
	int ok;
	if (d == NULL)
		return 0;
	for (k = 0; k < len; k++)
		d[k] = rom[h + RADRIVER_SMP_HEADER + k] ^ 0x80;
	snprintf(path, sizeof(path), "%s/sample_%08lX.wav", folder, OfsToPtr(h + RADRIVER_SMP_HEADER));
	ok = WriteWAV8(path, d, len, rate, ls != 0, ls, len - 1);
	free(d);
	return ok;
}

/*An ADPCM block as 16-bit samples (the 12-bit predictor << 4); returns the sample count*/
static unsigned long DecodeBlock(unsigned long h, short* out)
{
	unsigned long len = R32(h + 4), k, n = 0;
	int pred = 0, idx = 0, i;
	for (k = 0; k < len; k++)
	{
		unsigned int b = rom[h + RADRIVER_SMP_HEADER + k];
		if (drvVers != RADRIVER_VER_1)
			b ^= 0xEC;
		for (i = 0; i < 2; i++)
		{
			unsigned int nib = i == 0 ? b >> 4 : b & 15;
			pred += (short)ReadLE16((unsigned char*)&adpcmDiff[(idx * 16 + nib) * 2]);
			if (pred > 2047)
				pred = 2047;
			else if (pred < -2048)
				pred = -2048;
			out[n++] = (short)(pred * 16);
			idx = adpcmNext[idx * 8 + (nib & 7)];
			if (idx > 48)
				idx = 48;
		}
	}
	return n;
}

/*The shortest intro + section where the rest of the list repeats the section, 3 times or more and over
  at least half of the list (a short repeat at the end is part of the music, not its loop)*/
static void FindRepeat(const short* ord, int n, int* intro, int* section)
{
	int best = n, i, q;
	*intro = 0;
	*section = 0;
	for (i = 0; i < n; i++)
		for (q = 1; i + 2 * q <= n && i + q < best; q++)
		{
			int k, ok = (n - i) % q == 0 && (n - i) / q >= 3 && (n - i) * 2 >= n;
			for (k = i + q; ok && k < n; k++)
				ok = ord[k] == ord[k - q];
			if (ok)
			{
				best = i + q;
				*intro = i;
				*section = q;
			}
		}
}

/*A stream: its blocks in "blocks" (once each), then the order list as one WAV*/
static int WriteStream(const char* outPath, const RaStream* s, int num, unsigned long* done, int* numDone, int* blocksOut)
{
	char path[1200];
	short* ord = (short*)malloc(sizeof(short) * (size_t)s->numOrder);
	unsigned long total = 0, pos = 0, loopStart = 0, len;
	short* pcm;
	int i, j, intro, section, count, ok;

	if (ord == NULL)
		return 0;
	for (i = 0; i < s->numOrder; i++)
		ord[i] = (short)R16(s->order + 2UL * i);
	FindRepeat(ord, s->numOrder, &intro, &section);
	count = section ? intro + section : s->numOrder;

	snprintf(path, sizeof(path), "%s/blocks", outPath);
	_mkdir(path);
	for (i = 0; i < s->numBlocks; i++)
	{
		unsigned long h = Ptr(s->blocks + 4UL * i), n;
		int seen = 0;
		for (j = 0; j < *numDone && !seen; j++)
			seen = done[j] == h;
		if (seen || *numDone >= 4096)
			continue;
		done[(*numDone)++] = h;
		n = R32(h + 4) * 2;
		pcm = (short*)malloc(sizeof(short) * n);
		if (pcm == NULL)
			continue;
		DecodeBlock(h, pcm);
		snprintf(path, sizeof(path), "%s/blocks/sample_%08lX.wav", outPath, OfsToPtr(h + RADRIVER_SMP_HEADER));
		*blocksOut += WriteWAV16(path, pcm, n, s->rate, 0, 0, 0);
		free(pcm);
	}

	for (i = 0; i < count; i++)
		total += R32(Ptr(s->blocks + 4UL * ord[i]) + 4) * 2;
	pcm = (short*)malloc(sizeof(short) * (total ? total : 1));
	if (pcm == NULL)
	{
		free(ord);
		return 0;
	}
	for (i = 0; i < count; i++)
	{
		if (section && i == intro)
			loopStart = pos;
		pos += DecodeBlock(Ptr(s->blocks + 4UL * ord[i]), pcm + pos);
	}
	len = pos;
	snprintf(path, sizeof(path), "%s/stream%d.wav", outPath, num);
	/*R1 stops at the end of the list; later builds play it again from the start*/
	ok = WriteWAV16(path, pcm, len, s->rate, section || drvVers != RADRIVER_VER_1, loopStart, len - 1);
	printf("  Stream %d (0x%08lX): %d block(s), %d order entries, %.1f s at %lu Hz", num, OfsToPtr(s->order),
		s->numBlocks, s->numOrder, len / (double)s->rate, s->rate);
	if (section)
		printf(", %d intro entries then %d repeated %d times (written once, looped)", intro, section, (s->numOrder - intro) / section);
	printf("%s\n", ok ? "" : " - FAILED");
	free(pcm);
	free(ord);
	return ok;
}

/* ------------------------------------------------------------------------- */
/* Songs                                                                     */
/* ------------------------------------------------------------------------- */

typedef struct
{
	unsigned long time, seq;
	int trk, len;
	unsigned char d[24];
} RaEv;

static RaEv* evs;
static unsigned long numEvs, capEvs;

static void AddEv(int trk, unsigned long time, const unsigned char* d, int len)
{
	if (numEvs >= capEvs)
	{
		unsigned long cap = capEvs ? capEvs * 2 : 8192;
		RaEv* bigger = (RaEv*)realloc(evs, cap * sizeof(RaEv));
		if (bigger == NULL)
			return;
		evs = bigger;
		capEvs = cap;
	}
	evs[numEvs].time = time;
	evs[numEvs].seq = numEvs;
	evs[numEvs].trk = trk;
	evs[numEvs].len = len;
	memcpy(evs[numEvs].d, d, (size_t)len);
	numEvs++;
}

static void AddShort(int trk, unsigned long time, int status, int a, int b)
{
	unsigned char e[3];
	e[0] = (unsigned char)status;
	e[1] = (unsigned char)(a & 0x7F);
	e[2] = (unsigned char)(b & 0x7F);
	AddEv(trk, time, e, (status & 0xF0) == 0xC0 ? 2 : 3);
}

static void AddMarker(unsigned long time, const char* text)
{
	unsigned char e[24];
	int n = (int)strlen(text);
	if (n > 20)
		n = 20;
	e[0] = 0xFF;
	e[1] = 0x06;
	e[2] = (unsigned char)n;
	memcpy(e + 3, text, (size_t)n);
	AddEv(0, time, e, n + 3);
}

static int CompareEvs(const void* a, const void* b)
{
	const RaEv* x = (const RaEv*)a;
	const RaEv* y = (const RaEv*)b;
	if (x->trk != y->trk)
		return x->trk < y->trk ? -1 : 1;
	if (x->time != y->time)
		return x->time < y->time ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static void PutVarLen(FILE* f, unsigned long v)
{
	unsigned char b[5];
	int n = 0;
	b[n++] = (unsigned char)(v & 0x7F);
	while ((v >>= 7) != 0 && n < 5)
		b[n++] = (unsigned char)(0x80 | (v & 0x7F));
	while (n > 0)
		fputc(b[--n], f);
}

/*Format 1: track 0 = tempo and markers, then one track per MIDI channel the song uses*/
static int WriteMidi(const char* path, const int* used, unsigned long end)
{
	unsigned char head[14] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 0, RA_DIVISION >> 8, RA_DIVISION & 0xFF };
	unsigned long i = 0;
	int t, numTrk = 1, ok;
	FILE* f;
	for (t = 0; t < 16; t++)
		numTrk += used[t] != 0;
	qsort(evs, numEvs, sizeof(RaEv), CompareEvs);
	if ((f = OpenOutFile(path)) == NULL)
		return 0;
	head[11] = (unsigned char)numTrk;
	fwrite(head, 1, 14, f);
	for (t = 0; t <= 16; t++)
	{
		long lenPos, endPos;
		unsigned long last = 0;
		if (t > 0 && !used[t - 1])
		{
			while (i < numEvs && evs[i].trk == t)		/*a channel with no notes: left out*/
				i++;
			continue;
		}
		fwrite("MTrk\0\0\0\0", 1, 8, f);
		lenPos = ftell(f);
		for (; i < numEvs && evs[i].trk == t; i++)
		{
			PutVarLen(f, evs[i].time - last);
			last = evs[i].time;
			fwrite(evs[i].d, 1, (size_t)evs[i].len, f);
		}
		PutVarLen(f, end > last ? end - last : 0);
		fputc(0xFF, f);
		fputc(0x2F, f);
		fputc(0, f);
		endPos = ftell(f);
		fseek(f, lenPos - 4, SEEK_SET);
		fputc((int)((endPos - lenPos) >> 24) & 0xFF, f);
		fputc((int)((endPos - lenPos) >> 16) & 0xFF, f);
		fputc((int)((endPos - lenPos) >> 8) & 0xFF, f);
		fputc((int)(endPos - lenPos) & 0xFF, f);
		fseek(f, endPos, SEEK_SET);
	}
	ok = !ferror(f);
	fclose(f);
	return ok;
}

/*The driver's gain is volume >> 4 out of 16, linear: the MIDI velocity whose SoundFont gain matches*/
static int Velocity(unsigned int vol)
{
	int v = (int)floor(127.0 * sqrt((vol >> 4) / 16.0) + 0.5);
	return v < 1 ? 1 : v > 127 ? 127 : v;
}

/*Song n of the bank as a MIDI file; returns its length in seconds (0 if it failed)*/
static double ConvertSong(const RaBank* b, unsigned long n, const char* path, unsigned long regEnd)
{
	unsigned long p = Ptr(b->songs + 8 * n), loop = Ptr(b->songs + 8 * n + 4), tick = 0, steps;
	unsigned long tempo = 0;
	double sec = 0;
	int prog[16], slotOn[16][4], slotKey[16][4], slotMidi[16][4], used[16], ch, j, done = 0, looped = 0;

	numEvs = 0;
	for (ch = 0; ch < 16; ch++)
	{
		prog[ch] = -1;
		used[ch] = 0;
		for (j = 0; j < 4; j++)
			slotOn[ch][j] = slotKey[ch][j] = slotMidi[ch][j] = 0;
		/*the driver has no volume or pan: full volume, centre*/
		AddShort(ch + 1, 0, 0xB0 | ch, 7, 127);
		AddShort(ch + 1, 0, 0xB0 | ch, 10, 64);
	}
	for (steps = 0; !done && p + 5 <= regEnd && steps < 2000000; steps++)
	{
		unsigned int st = rom[p], key, vol;
		if (p == loop && !looped)
		{
			AddMarker(tick, "loopStart");
			looped = 1;
		}
		ch = st & 15;
		switch (EventMap[st])
		{
		case RADRIVER_EVENT_DELTA:
		{
			unsigned long d = ((unsigned long)st << 8) | rom[p + 1];
			tick += d;
			if (tempo)
				sec += d * 65536.0 / tempo / RA_FRAME_HZ;
			p += 2;
			break;
		}
		case RADRIVER_EVENT_NOTEOFF:
			key = rom[p + 1];
			for (j = 0; j < 4; j++)
				if (slotOn[ch][j] && slotKey[ch][j] == (int)key)
				{
					if (slotMidi[ch][j])
						AddShort(ch + 1, tick, 0x80 | ch, (int)key, 64);
					slotOn[ch][j] = 0;
					break;
				}
			p += 3;
			break;
		case RADRIVER_EVENT_NOTEON:
		{
			int held = 0;
			key = rom[p + 1];
			vol = rom[p + 2];
			for (j = 0; j < 4; j++)
				held |= slotOn[ch][j] && slotKey[ch][j] == (int)key;
			if (prog[ch] >= 0 && !held)
				for (j = 0; j < 4; j++)
					if (!slotOn[ch][j])
					{
						slotOn[ch][j] = 1;
						slotKey[ch][j] = (int)key;
						/*a volume under 16 is silent*/
						slotMidi[ch][j] = (vol >> 4) != 0 && key < 128;
						if (slotMidi[ch][j])
						{
							AddShort(ch + 1, tick, 0x90 | ch, (int)key, Velocity(vol));
							used[ch] = 1;
						}
						break;
					}
			p += 3;
			break;
		}
		case RADRIVER_EVENT_PROGRAM:
			if (rom[p + 1] < b->numSamples && rom[p + 1] < 128)
			{
				prog[ch] = rom[p + 1];
				AddShort(ch + 1, tick, 0xC0 | ch, prog[ch], 0);
			}
			p += 2;
			break;
		case RADRIVER_EVENT_SKIP1:
			p += 2;
			break;
		case RADRIVER_EVENT_TEMPO:
		{
			unsigned char e[6];
			unsigned long us;
			tempo = ReadBE32(&rom[p + 1]);
			p += 5;
			if (tempo == 0)
				break;
			us = (unsigned long)(RA_DIVISION * 1000000.0 * 65536.0 / tempo / RA_FRAME_HZ + 0.5);
			if (us > 0xFFFFFF)
				us = 0xFFFFFF;
			e[0] = 0xFF;
			e[1] = 0x51;
			e[2] = 3;
			e[3] = (unsigned char)(us >> 16);
			e[4] = (unsigned char)(us >> 8);
			e[5] = (unsigned char)us;
			AddEv(0, tick, e, 6);
			break;
		}
		case RADRIVER_EVENT_LOOP:
			if (looped)
				AddMarker(tick, "loopEnd");
			done = 1;
			break;
		case RADRIVER_EVENT_END:
			done = 1;		/*the driver reads on into whatever follows; the game stops the song*/
			break;
		default:
			p++;
			break;
		}
	}
	if (!done)
		printf("  WARNING: song %lu has no end\n", n + 1);
	for (ch = 0; ch < 16; ch++)
		for (j = 0; j < 4; j++)
			if (slotOn[ch][j] && slotMidi[ch][j])
				AddShort(ch + 1, tick, 0x80 | ch, slotKey[ch][j], 64);
	return WriteMidi(path, used, tick) ? (sec > 0 ? sec : 0.001) : 0;
}

/*The bank's samples as a SoundFont: program (banks 0 and 128) = sample index, key 60 at 11025 Hz*/
static int WriteSoundFont(const char* outPath, const RaBank* b)
{
	char name[512], path[1200], pn[32];
	size_t len = strlen(outPath), i;
	SF2File* sf;
	unsigned long k, s;
	int ok, presets = 0;

	for (i = 0; i < len && i + 1 < sizeof(name); i++)
		name[i] = (outPath[i] == '/' || outPath[i] == '\\' || outPath[i] == ':') ? '_' : outPath[i];
	name[i] = '\0';
	snprintf(path, sizeof(path), "%s/%s.sf2", outPath, name);
	if ((sf = SF2New(name)) == NULL)
		return 0;
	for (s = 0; s < b->numSamples && s < 128; s++)
	{
		unsigned long h = Ptr(b->samples + 4 * s), n = R32(h + 4), ls = R32(h + 8);
		int16_t* d = (int16_t*)malloc(sizeof(int16_t) * (n + 8));
		int idx, inst;
		if (d == NULL)
			continue;
		for (k = 0; k < n; k++)
			d[k] = (int16_t)((signed char)rom[h + RADRIVER_SMP_HEADER + k] * 256);
		for (k = 0; ls && k < 8; k++)
			d[n + k] = d[ls + k % (n - ls)];
		snprintf(pn, sizeof(pn), "Smp %08lX", OfsToPtr(h + RADRIVER_SMP_HEADER));
		/*the driver's pitch table takes middle C as 261 Hz: +4 cents*/
		idx = SF2AddSample(sf, pn, d, ls ? n + 8 : n, RADRIVER_PCM_RATE, 60, 4, ls, ls ? n : 0);
		free(d);
		if (idx < 0)
			continue;
		snprintf(pn, sizeof(pn), "Sample %lu", s);
		inst = SF2NewInstrument(sf, pn);
		SF2NewInstZone(sf);
		SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, 0, 127);
		SF2InstGen(sf, SF2_GEN_RELEASE_VOL, -12000);		/*a note off cuts the sample*/
		SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, ls ? 1 : 0);
		SF2InstGen(sf, SF2_GEN_ROOT_KEY, 60);
		SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
		SF2AddPreset(sf, pn, (int)s, 0, inst);
		SF2AddPreset(sf, pn, (int)s, 128, inst);		/*for players that force drums on channel 10*/
		presets++;
	}
	ok = SF2Write(sf, path);
	SF2Free(sf);
	if (ok)
		printf("SoundFont: %d preset(s) written to %s\n", presets, path);
	return ok;
}

/* ------------------------------------------------------------------------- */
/* The handler                                                               */
/* ------------------------------------------------------------------------- */

int RADriverProc(const ConvContext* ctx)
{
	RaBank banks[RADRIVER_MAX_BANKS];
	RaStream* streams;
	unsigned long callAt[RA_MAX_CALLS], callRate[RA_MAX_CALLS], o, fixed = 0, regEnd;
	unsigned long* done;
	char path[1200];
	int numBanks = 0, numStreams = 0, numCalls, i, j, songs = 0, wavs = 0, blocks = 0, streamsOut = 0, numDone = 0, err = 0;
	unsigned long n;
	static unsigned char keys[1024];

	rom = ctx->romData;
	romLen = ctx->romSize;
	regEnd = romLen;
	SetEventMap();
	drvVers = FindVersion();
	FindAdpcmTables();

	for (o = 0; o + 16 <= romLen && numBanks < RADRIVER_MAX_BANKS; o += 4)
		if (R32(o + 4) && BankOk(o, &banks[numBanks]))
			numBanks++;
	streams = (RaStream*)malloc(sizeof(RaStream) * RADRIVER_MAX_STREAMS);
	done = (unsigned long*)malloc(sizeof(unsigned long) * 4096);
	if (streams == NULL || done == NULL)
	{
		free(streams);
		free(done);
		return -1;
	}
	for (o = 0; o + 8 <= romLen && numStreams < RADRIVER_MAX_STREAMS; o += 4)
		if (IsROMPtr(R32(o)) && IsROMPtr(R32(o + 4)) && StreamOk(o, &streams[numStreams]))
		{
			numStreams++;
			o += 4;		/*the next pair, if any*/
		}

	numCalls = FindInitCalls(callAt, callRate);
	if (drvVers == RADRIVER_VER_N || numCalls == 0)
		fixed = FixedRate();
	for (i = 0; i < numBanks; i++)
		banks[i].rate = numCalls ? BankRate(&banks[i], callAt, callRate, numCalls) : fixed;
	/*a stream plays at the rate of the bank nearest to it*/
	for (i = 0; i < numStreams; i++)
	{
		unsigned long best = 0xFFFFFFFF;
		streams[i].rate = fixed;
		for (j = 0; j < numBanks; j++)
		{
			unsigned long d = banks[j].ofs > streams[i].order ? banks[j].ofs - streams[i].order : streams[i].order - banks[j].ofs;
			if (d < best && banks[j].rate)
			{
				best = d;
				streams[i].rate = banks[j].rate;
			}
		}
		if (streams[i].rate == 0)
			streams[i].rate = RADRIVER_PCM_RATE;
	}

	printf("RADriver%s, %d sound bank(s), %d music stream(s)\n", drvVers == RADRIVER_VER_1 ? " (R1)" : drvVers == RADRIVER_VER_2 ? " (R2/R3)" :
		drvVers == RADRIVER_VER_N ? " (later branch)" : "", numBanks, numStreams);
	if (numBanks == 0 && numStreams == 0)
	{
		printf("ERROR: no RADriver sound bank or music stream found!\n");
		free(streams);
		free(done);
		return -1;
	}

	snprintf(path, sizeof(path), "%s/samples", ctx->outPath);
	_mkdir(path);
	evs = NULL;
	numEvs = capEvs = 0;
	for (i = 0; i < numBanks; i++)
	{
		const RaBank* b = &banks[i];
		printf("Sound bank at 0x%08lX: %lu sample(s), %lu song(s), mix rate %lu Hz\n", OfsToPtr(b->ofs), b->numSamples, b->numSongs, b->rate);
		/*sequenced songs set their own keys; the SoundFont keeps key 60 = 11025 Hz*/
		if (b->numSongs == 0)
			FindSampleKeys(b, keys);
		else
			memset(keys, 60, b->numSamples);
		for (n = 0; n < b->numSamples; n++)
		{
			unsigned long h = Ptr(b->samples + 4 * n);
			int seen = 0;
			for (j = 0; j < numDone && !seen; j++)
				seen = done[j] == h;
			if (seen || numDone >= 4096)
				continue;
			done[numDone++] = h;
			wavs += WritePcm(path, h, KeyRate(keys[n]));
		}
		for (n = 0; n < b->numSongs; n++)
		{
			char mid[1200];
			double sec;
			songs++;
			snprintf(mid, sizeof(mid), "%s/song%d.mid", ctx->outPath, songs);
			sec = ConvertSong(b, n, mid, regEnd);
			printf("  Song %d (0x%08lX): %.1f s%s\n", songs, OfsToPtr(Ptr(b->songs + 8 * n)), sec, sec > 0 ? "" : " - FAILED");
			if (sec <= 0)
				err = 1;
		}
		if (b->numSongs && !WriteSoundFont(ctx->outPath, b))
			err = 1;
	}
	free(evs);
	evs = NULL;

	if (numStreams && adpcmDiff == NULL)
	{
		printf("ERROR: the driver's ADPCM tables were not found; the music streams are not written!\n");
		err = 1;
	}
	else
		for (i = 0; i < numStreams; i++)
		{
			for (j = 0; j < i; j++)
				if (streams[j].blocks == streams[i].blocks && streams[j].order == streams[i].order)
					break;
			if (j < i)
			{
				printf("  Stream %d: the same as stream %d\n", i + 1, j + 1);
				continue;
			}
			streamsOut += WriteStream(ctx->outPath, &streams[i], i + 1, done, &numDone, &blocks);
		}

	printf("%d song(s), %d stream(s), %d sample(s) written to samples, %d ADPCM block(s) to blocks\n", songs, streamsOut, wavs, blocks);
	free(streams);
	free(done);
	return err ? -1 : (songs + streamsOut + wavs > 0);
}
