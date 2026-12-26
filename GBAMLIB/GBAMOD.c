/*GBAMODPlay (by Logic State)*/
/*A ProTracker/XM-style software mixer.

  The games' music is modules converted to a GBA format whose 8-byte magic gives the version
  (Will's research notes, gbamodplay_technical_reference.md):
  - "GBAMOD1." (version 1, Pinball Challenge Deluxe): 4 channels, a 296-entry step table, 31 sample
    headers, orders, stored rows per pattern, 4-byte ProTracker cells, then the module's own samples.
  - "GBAMOD2." (version 2, Aero the Acro-Bat, Zapper): up to 8 channels, step and Amiga period
    tables, the same headers and cells; the sample data is in a shared bank (31 headers, then the
    PCM) unless the module's flag says its samples follow its patterns. A sound effect bank holds
    {offset, length, ?, volume, loop start, loop length, ?} entries.
  - "GBAMOD30" (version 3, all the later games): up to 12 channels, XM linear or Amiga frequencies,
    BPM and speed, and patterns as three run-length streams per channel (note and instrument,
    volume column, effect). Samples are in a 256-slot bank {u16 length, finetune, volume, loop
    start, loop length, relative note} followed by the PCM (later games: {u32 length, finetune,
    volume, loop start, loop length, relative note, 0}); sound effects in a bank of {offset, length,
    finetune, volume, loop start, loop length, rate, compressed} entries.
  All sample data is 8-bit signed.

  Each module is converted back to the format it was made in, as far as the data shows it:
  versions 1 and 2 are ProTracker modules (.mod), version 3 has XM's features (linear frequencies,
  relative notes, a volume column) and is written as .xm. There are no names in the data: modules
  are numbered in ROM order (song1, song2...). Every sample is also written as a WAV file:
  "samples" for those the modules play, "fx" for the rest (the sound effects and unused samples).

  The modules are found by their magic and the banks by their structure: no address is needed
  in the gamelist. Written from Will's notes; no code of the player is used.*/
#include "pch.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "GBAMOD.h"

#define GMP_MAX_MODS	128
#define GMP_V1_HDR		0x730
#define GMP_V2_HDR		0x1AF8
#define GMP_V3_BANK		0xC00		/*256 sample headers of 12 bytes*/
#define GMP_V2_BANK		0x174		/*31 sample headers of 12 bytes*/

typedef struct
{
	unsigned long ofs;
	int ver;
	int channels, songLen, numPats, rows, linear, speed, bpm;
	unsigned long patBytes, smpBytes;
	unsigned long smpData;		/*v1, v2 with own samples: the PCM after the patterns*/
	int ownSamples;
	long bank;					/*v2, v3: the sample bank used, or -1*/
	int bankEsz;				/*its header size: 12, or 16 in the later v3 banks*/
	unsigned long ordOfs, hdrSize;	/*v3: where the orders are; the header's size*/
	unsigned long patStart[256];	/*v3: where each pattern is*/
} GmpModule;

/*One sample to write as a WAV (bank slots, module samples, sound effects)*/
typedef struct
{
	unsigned long ofs, len, rate, loopStart, loopLen;
	int used, adpcm;			/*adpcm: len bytes of 4-bit ADPCM (Super Puzzle Fighter's effects)*/
} GmpWav;

static unsigned char* rom;
static int drvVers;
static unsigned long regStart, regEnd;
static GmpWav* wavs;
static int numWavs, capWavs;
static int emptyIns;			/*instruments of the last XM whose bank slot is empty*/

static unsigned long R32(unsigned long o) { return ReadLE32(&rom[o]); }
static unsigned int R16(unsigned long o) { return ReadLE16(&rom[o]); }
static int S16(unsigned long o) { return (short)ReadLE16(&rom[o]); }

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
		GmpWav* n = (GmpWav*)realloc(wavs, sizeof(GmpWav) * (size_t)cap);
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
	wavs[numWavs].adpcm = 0;
	return numWavs++;
}

/*Version 3 effect bytes: 0x00-0x23 are XM's effects 0-Z*/
static void SetEventMap(void)
{
	int c;
	memset(EventMap, 0, sizeof(EventMap));
	for (c = 0x00; c <= 0x23; c++)
		EventMap[c] = GBAMOD_EVENT_XM;
	EventMap[0x01] = GBAMOD_EVENT_PORTA_UP;
	EventMap[0x02] = GBAMOD_EVENT_PORTA_DOWN;
}

/* ------------------------------------------------------------------------- */
/* Finding the modules                                                       */
/* ------------------------------------------------------------------------- */

static int ReadV1(unsigned long o, GmpModule* m)
{
	unsigned long sum = 0, smp = 0, rate;
	int p, i;
	if (o + GMP_V1_HDR > regEnd)
		return 0;
	m->channels = 4;
	m->patBytes = R32(o + 8);
	m->smpBytes = R32(o + 12);
	rate = R32(o + 16);
	m->songLen = (int)R32(o + 20);
	m->numPats = (int)R32(o + 0x62C);
	if (rate < 4000 || rate > 65536 || m->songLen < 1 || m->songLen > 128 || m->numPats < 1 || m->numPats > 64)
		return 0;
	for (p = 0; p < m->numPats; p++)
	{
		if (rom[o + 0x6B0 + p] > 64)
			return 0;
		sum += rom[o + 0x6B0 + p] * 16UL;
	}
	if (sum != m->patBytes || o + GMP_V1_HDR + m->patBytes + m->smpBytes > regEnd)
		return 0;
	for (i = 0; i < m->songLen; i++)
		if (rom[o + 0x630 + i] >= m->numPats)
			return 0;
	for (i = 0; i < 31; i++)
	{
		if (R16(o + 0x4B8 + i * 12 + 4) > 64)
			return 0;
		smp += R16(o + 0x4B8 + i * 12);
	}
	if (smp > m->smpBytes)
		return 0;
	m->ownSamples = 1;
	m->smpData = o + GMP_V1_HDR + m->patBytes;
	m->linear = 0;
	m->speed = 6;
	m->bpm = 125;
	return 1;
}

static int ReadV2(unsigned long o, GmpModule* m)
{
	unsigned long sum = 0, rate;
	int p, i;
	if (o + GMP_V2_HDR > regEnd)
		return 0;
	m->channels = (int)R32(o + 8);
	m->patBytes = R32(o + 12);
	m->smpBytes = R32(o + 16);
	rate = R32(o + 20);
	m->songLen = (int)R32(o + 24);
	m->numPats = (int)R32(o + 0x1870);
	if (m->channels < 1 || m->channels > 8 || rate < 4000 || rate > 65536 || m->songLen < 1 || m->songLen > 128 ||
		m->numPats < 1 || m->numPats > 64)
		return 0;
	for (p = 0; p < m->numPats; p++)
	{
		unsigned long r = R32(o + 0x18F4 + p * 4);
		if (r > 64)
			return 0;
		sum += r * 4UL * (unsigned long)m->channels;
	}
	if (sum != m->patBytes || o + GMP_V2_HDR + m->patBytes > regEnd)
		return 0;
	for (i = 0; i < m->songLen; i++)
		if (rom[o + 0x1874 + i] >= m->numPats)
			return 0;
	for (i = 0; i < 31; i++)
		if (R16(o + 0x16FC + i * 12 + 4) > 64)
			return 0;
	m->ownSamples = (long)R32(o + 0x1AF4) < 0;
	m->smpData = o + GMP_V2_HDR + m->patBytes;
	if (m->ownSamples && m->smpData + m->smpBytes > regEnd)
		return 0;
	m->linear = 0;
	m->speed = 6;
	m->bpm = 125;
	return 1;
}

/*The three v3 header layouts: the first is NFSU2's (Will's notes); the second adds the mix rate after
  the channels (Asterix XXL, Medal of Honor, Porsche Unleashed); the third also keeps v2's step and
  period tables and a 32-bit instrument map (Stuntman, Super Puzzle Fighter). Each field's offset.*/
typedef struct
{
	unsigned long songLen, numPats, rows, freq, bpm, speed, orders, pats, data;
} GmpV3Layout;

static const GmpV3Layout v3Layouts[3] =
{
	{ 0x34, 0x138, 0x13C, 0x140, 0x144, 0x148, 0x14C, 0x24C, 0x650 },
	{ 0x38, 0x13C, 0x140, 0x144, 0x148, 0x14C, 0x150, 0x250, 0x654 },
	{ 0x38, 0x1B1C, 0x1B20, 0x1B24, 0x1B28, 0x1B2C, 0x1B30, 0x1C30, 0x2034 },
};

static int ReadV3Layout(unsigned long o, GmpModule* m, const GmpV3Layout* L)
{
	unsigned long t;
	int i, offsets = 1;
	if (o + L->data > regEnd)
		return 0;
	m->channels = (int)R32(o + 0x28);
	m->songLen = (int)R32(o + L->songLen);
	m->numPats = (int)R32(o + L->numPats);
	m->rows = (int)R32(o + L->rows);
	m->linear = R32(o + L->freq) == 0;
	m->bpm = (int)R32(o + L->bpm);
	m->speed = (int)R32(o + L->speed);
	m->ordOfs = o + L->orders;
	m->hdrSize = L->data;
	/*the orders end with 0xFF; some games store 255 as the song length*/
	for (i = 0; i < 256 && rom[m->ordOfs + i] != 0xFF; i++)
		;
	if (m->songLen < 1 || m->songLen > i)
		m->songLen = i;
	if (m->channels < 1 || m->channels > 12 || m->songLen < 1 || m->songLen > 256 || m->numPats < 1 ||
		m->numPats > 256 || m->rows < 1 || m->rows > 256 || R32(o + L->freq) > 1 || m->bpm < 1 || m->bpm > 255 ||
		m->speed < 1 || m->speed > 255)
		return 0;
	for (i = 0; i < m->songLen; i++)
		if (rom[m->ordOfs + i] >= m->numPats)
			return 0;
	/*the pattern table holds offsets (from 0, rising) or, in some games, each pattern's size*/
	if (R32(o + L->pats) != 0)
		offsets = 0;
	for (i = 1; i < m->numPats && offsets; i++)
		if (R32(o + L->pats + i * 4) <= R32(o + L->pats + (i - 1) * 4))
			offsets = 0;
	t = o + L->data;
	for (i = 0; i < m->numPats; i++)
	{
		unsigned long v = R32(o + L->pats + i * 4);
		m->patStart[i] = offsets ? o + L->data + v : t;
		t += v;
		if (v > 0x100000 || m->patStart[i] + 0x14 > regEnd)
			return 0;
	}
	/*the first pattern's first block must hold together*/
	t = m->patStart[0];
	if (R32(t + 4) > R32(t + 16) || R32(t + 8) > R32(t + 16) || t + 0x14 + R32(t + 16) > regEnd)
		return 0;
	m->ownSamples = 0;
	return 1;
}

static int ReadV3(unsigned long o, GmpModule* m)
{
	int k;
	for (k = 0; k < 3; k++)
		if (ReadV3Layout(o, m, &v3Layouts[k]))
			return 1;
	return 0;
}

static int FindModules(GmpModule* list, int max)
{
	unsigned long o;
	int n = 0;
	for (o = regStart; o + 8 <= regEnd && n < max; o += 4)
	{
		GmpModule m;
		if (memcmp(&rom[o], "GBAMOD", 6) != 0)
			continue;
		memset(&m, 0, sizeof(m));
		m.ofs = o;
		m.bank = -1;
		if (memcmp(&rom[o + 6], "1.", 2) == 0 && ReadV1(o, &m))
			m.ver = GBAMOD_VER_1;
		else if (memcmp(&rom[o + 6], "2.", 2) == 0 && ReadV2(o, &m))
			m.ver = GBAMOD_VER_2;
		else if (memcmp(&rom[o + 6], "30", 2) == 0 && ReadV3(o, &m))
			m.ver = GBAMOD_VER_3;
		else
			continue;
		list[n++] = m;
	}
	return n;
}

/* ------------------------------------------------------------------------- */
/* Patterns                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct
{
	unsigned short note;	/*v1/v2: step/period index (0x1FF = none); v3: XM note (0 = none)*/
	unsigned char ins, vol, fx, prm;
} GmpCell;

/*v1/v2: 64 rows x channels; rows the module does not store are empty*/
static void ReadPatternV12(const GmpModule* m, int pat, GmpCell* cells)
{
	unsigned long o = m->ofs + (m->ver == GBAMOD_VER_1 ? GMP_V1_HDR : GMP_V2_HDR), rows;
	int p, i;
	for (p = 0; p < pat; p++)
		o += (m->ver == GBAMOD_VER_1 ? rom[m->ofs + 0x6B0 + p] : R32(m->ofs + 0x18F4 + p * 4)) * 4UL * (unsigned long)m->channels;
	rows = m->ver == GBAMOD_VER_1 ? rom[m->ofs + 0x6B0 + pat] : R32(m->ofs + 0x18F4 + pat * 4);
	for (i = 0; i < 64 * m->channels; i++)
	{
		GmpCell* c = &cells[i];
		memset(c, 0, sizeof(*c));
		c->note = 0x1FF;
		if ((unsigned long)i < rows * (unsigned long)m->channels)
		{
			unsigned int a = R16(o + i * 4UL), b = R16(o + i * 4UL + 2);
			c->note = (unsigned short)(a & 0x1FF);
			c->ins = (unsigned char)((a >> 9) & 31);
			c->fx = (unsigned char)(b >> 8);
			c->prm = (unsigned char)(b & 0xFF);
		}
	}
}

/*v3: one run-length stream ({count, value} or {count, hi, lo} runs), read as the player reads it:
  a new run is taken at the start and whenever the last one is used up*/
static void ReadRle(unsigned long s, unsigned long end, int wide, int rows, unsigned short* out, int stride)
{
	int cnt = 0, r, k;
	unsigned int val = 0;
	for (r = 0; r < rows; r++)
	{
		for (k = 0; k < 2; k++)
		{
			if (k == 0 ? r != 0 : cnt > 0)
				continue;
			if (s + (wide ? 3 : 2) > end)
			{
				cnt = 0x7FFFFFFF;		/*past the stream: empty rows*/
				val = 0;
				break;
			}
			cnt = rom[s];
			val = wide ? ((unsigned int)rom[s + 1] << 8 | rom[s + 2]) : rom[s + 1];
			s += wide ? 3 : 2;
		}
		cnt--;
		out[r * stride] = (unsigned short)val;
	}
}

static int ReadPatternV3(const GmpModule* m, int pat, GmpCell* cells)
{
	unsigned long blk = m->patStart[pat];
	unsigned short* v = (unsigned short*)malloc(sizeof(unsigned short) * (size_t)m->rows * 3);
	int c, r;
	if (v == NULL)
		return 0;
	for (c = 0; c < m->channels; c++)
	{
		unsigned long base = blk + 0x14, len;
		if (blk + 0x14 > regEnd)
		{
			free(v);
			return 0;
		}
		len = R32(blk + 16);
		if (base + len > regEnd || R32(blk + 4) > len || R32(blk + 8) > len)
		{
			free(v);
			return 0;
		}
		ReadRle(base, base + R32(blk + 4), 1, m->rows, &v[0], 3);
		ReadRle(base + R32(blk + 4), base + R32(blk + 8), 0, m->rows, &v[1], 3);
		ReadRle(base + R32(blk + 8), base + len, 1, m->rows, &v[2], 3);
		for (r = 0; r < m->rows; r++)
		{
			GmpCell* x = &cells[r * m->channels + c];
			unsigned int n = v[r * 3] >> 7, vol = v[r * 3 + 1];
			x->note = (unsigned short)(n >= 1 && n <= 97 ? n : 0);
			x->ins = (unsigned char)(v[r * 3] & 0x7F);
			x->vol = (unsigned char)(vol >= 1 && vol <= 65 ? 0x10 + vol - 1 : 0);
			x->fx = (unsigned char)(v[r * 3 + 2] >> 8);
			x->prm = (unsigned char)(v[r * 3 + 2] & 0xFF);
		}
		blk = base + len;
	}
	free(v);
	return 1;
}

/* ------------------------------------------------------------------------- */
/* Banks                                                                     */
/* ------------------------------------------------------------------------- */

/*Fields of slot s of a bank with esz-byte headers (12: u16 length; 16: u32 length)*/
static unsigned long SLen(unsigned long b, int esz, int s) { unsigned long e = b + (unsigned long)s * esz; return esz == 16 ? R32(e) : R16(e); }
static int SFine(unsigned long b, int esz, int s) { return S16(b + (unsigned long)s * esz + (esz == 16 ? 4 : 2)); }
static unsigned int SVol(unsigned long b, int esz, int s) { return R16(b + (unsigned long)s * esz + (esz == 16 ? 6 : 4)); }
static unsigned int SLoopStart(unsigned long b, int esz, int s) { return R16(b + (unsigned long)s * esz + (esz == 16 ? 8 : 6)); }
static unsigned int SLoopLen(unsigned long b, int esz, int s) { return R16(b + (unsigned long)s * esz + (esz == 16 ? 10 : 8)); }
static int SRel(unsigned long b, int esz, int s) { return S16(b + (unsigned long)s * esz + (esz == 16 ? 12 : 10)); }

/*v3 sample bank: 256 headers and the PCM. Returns the number of slots used, 0 if it is not one*/
static int V3BankOk(unsigned long o, int esz)
{
	unsigned long tot = 0;
	int i, n = 0;
	if (o + 256UL * esz > regEnd)
		return 0;
	for (i = 0; i < 256; i++)
	{
		unsigned long len = SLen(o, esz, i);
		unsigned int vol = SVol(o, esz, i), ls = SLoopStart(o, esz, i), ll = SLoopLen(o, esz, i);
		int fine = SFine(o, esz, i), rel = SRel(o, esz, i);
		if (vol > 64 || fine < -128 || fine > 127 || rel < -96 || rel > 96)
			return 0;
		if (esz == 16 && (R16(o + i * 16UL + 14) != 0 || len > 0x100000))
			return 0;
		if (len == 0)
			continue;				/*an empty slot may keep its other fields*/
		if (ls + ll > len)
			return 0;
		n++;
		tot += len;
	}
	if (o + 256UL * esz + tot > regEnd)
		return 0;
	return n;
}

/*v2 sample bank: 31 headers {length, finetune, volume, loop start, loop length, 0} and the PCM*/
static int V2BankOk(unsigned long o)
{
	unsigned long tot = 0;
	int i, n = 0;
	if (o + GMP_V2_BANK > regEnd)
		return 0;
	for (i = 0; i < 31; i++)
	{
		unsigned long e = o + i * 12UL;
		unsigned int len = R16(e), fine = R16(e + 2), vol = R16(e + 4), ls = R16(e + 6), ll = R16(e + 8);
		if (R16(e + 10) != 0 || fine > 15 || vol > 64)
			return 0;
		if (len == 0)
			continue;
		if (ll && ls + ll > len)
			return 0;
		n++;
		tot += len;
	}
	if (o + GMP_V2_BANK + tot > regEnd)
		return 0;
	return n;
}

/*Sound effect bank: u32 count, count entries (20 bytes in v2, 24 in v3 with the rate at +16) whose
  offsets follow each other from 0, then the PCM. Returns the count, 0 if it is not one*/
static int SfxBankOk(unsigned long o, int esz, int ver)
{
	unsigned long count, i, next = 0;
	if (o + 4 > regEnd)
		return 0;
	count = R32(o);
	if (count < 2 || count > 1024 || o + 4 + count * esz > regEnd)
		return 0;
	for (i = 0; i < count; i++)
	{
		unsigned long e = o + 4 + i * esz, len = R32(e + 4);
		if (R32(e) != next || len > 0x400000 || R16(e + 10) > 64)
			return 0;
		if (esz == 24 && len != 0 && (R32(e + 16) < 2000 || R32(e + 16) > 65536 || rom[e + 20] > 1))
			return 0;
		/*v3 games with 20-byte entries: +16 is a rate, 0 (the mix rate) or 1 (ADPCM)*/
		if (esz == 20 && ver == GBAMOD_VER_3 && R32(e + 16) > 1 && (R32(e + 16) < 2000 || R32(e + 16) > 65536))
			return 0;
		next += len;
	}
	if (next == 0 || o + 4 + count * esz + next > regEnd)
		return 0;
	return (int)count;
}

/*Data address of slot "slot" in a bank whose headers start at o and PCM follows them*/
static unsigned long BankData(unsigned long o, int slots, int esz, int slot)
{
	unsigned long d = o + (unsigned long)slots * esz;
	int i;
	for (i = 0; i < slot; i++)
		d += SLen(o, esz, i);
	return d;
}

static int InModule(const GmpModule* mods, int numMods, unsigned long o)
{
	int i;
	for (i = 0; i < numMods; i++)
		if (o >= mods[i].ofs && o < mods[i].ofs + (mods[i].ver == GBAMOD_VER_3 ? mods[i].hdrSize : GMP_V2_HDR))
			return 1;
	return 0;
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
static void Put16BE(Buf* b, unsigned int v) { Put8(b, (v >> 8) & 0xFF); Put8(b, v & 0xFF); }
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

/*ProTracker periods C-1..B-3 (finetune 0)*/
static const unsigned short ptPeriods[36] =
{
	856, 808, 762, 720, 678, 640, 604, 570, 538, 508, 480, 453,
	428, 404, 381, 360, 339, 320, 302, 285, 269, 254, 240, 226,
	214, 202, 190, 180, 170, 160, 151, 143, 135, 127, 120, 113
};

/*The Amiga period of a v1/v2 note index (8 per semitone): v1 counts from B-0 (0) and C-1 (8),
  v2 uses the period table in the module (8 = C-0)*/
static unsigned int Period(const GmpModule* m, unsigned int n)
{
	if (n == 0x1FF)
		return 0;
	if (m->ver == GBAMOD_VER_2)
		return n < 976 ? R16(m->ofs + 0xF5C + n * 2) : 0;
	n /= 8;
	if (n == 0)
		return 907;
	if (n <= 36)
		return ptPeriods[n - 1];
	return (unsigned int)(113.0 * pow(2.0, -(double)(n - 36) / 12.0) + 0.5);
}

/*Sample i (0-30) of a v1/v2 module: header and data address*/
static void ModSample(const GmpModule* m, int i, unsigned long* hdr, unsigned long* data)
{
	unsigned long h = m->ofs + (m->ver == GBAMOD_VER_1 ? 0x4B8 : 0x16FC);
	*hdr = h + i * 12UL;
	if (m->ownSamples)
	{
		int k;
		unsigned long d = m->smpData;
		for (k = 0; k < i; k++)
			d += R16(h + k * 12UL);
		*data = d;
	}
	else if (m->bank >= 0)
		*data = BankData((unsigned long)m->bank, 31, 12, i);
	else
		*data = 0;
}

/*ProTracker's C-2 rate on a PAL Amiga (period 428), which the players' period and step tables are
  built on, adjusted by the finetune*/
static unsigned long ModRate(unsigned int fine)
{
	int f = (int)(fine & 15);
	if (f > 7)
		f -= 16;
	return (unsigned long)(7093789.2 / 856.0 * pow(2.0, f / 96.0) + 0.5);
}

static int WriteMOD(const char* path, const char* title, const GmpModule* m)
{
	unsigned long ordOfs = m->ofs + (m->ver == GBAMOD_VER_1 ? 0x630 : 0x1874);
	GmpCell* cells = (GmpCell*)malloc(sizeof(GmpCell) * 64 * (size_t)m->channels);
	unsigned char usedIns[32] = { 0 };
	int i, p, maxPat = 0, ok;
	char tag[8], nm[32];
	Buf b = { 0 };

	if (cells == NULL)
		return 0;
	for (i = 0; i < m->songLen; i++)
		if (rom[ordOfs + i] > maxPat)
			maxPat = rom[ordOfs + i];
	for (p = 0; p <= maxPat; p++)
	{
		ReadPatternV12(m, p, cells);
		for (i = 0; i < 64 * m->channels; i++)
			usedIns[cells[i].ins] = 1;
	}

	PutStr(&b, title, 20);
	for (i = 0; i < 31; i++)
	{
		unsigned long h, d, len, ls, ll;
		ModSample(m, i, &h, &d);
		len = R16(h);
		ls = R16(h + 6);
		ll = R16(h + 8);
		if (d == 0 || d + len > regEnd)
			len = 0;
		nm[0] = 0;
		if (len)
			snprintf(nm, sizeof(nm), "sample_%08lX", OfsToPtr(d));
		PutStr(&b, nm, 22);
		Put16BE(&b, (unsigned int)((len + 1) / 2));
		Put8(&b, R16(h + 2) & 15);
		Put8(&b, len ? R16(h + 4) : 0);
		if (len && ll > 1 && ls + ll <= len)
		{
			Put16BE(&b, (unsigned int)(ls / 2));
			Put16BE(&b, (unsigned int)(ll / 2));
		}
		else
		{
			Put16BE(&b, 0);
			Put16BE(&b, 1);
		}
		if (len)
		{
			/*the WAV takes the bank's own header when there is one (a module's length can run past it)*/
			unsigned long wh = m->ownSamples ? h : (unsigned long)m->bank + i * 12UL;
			if (R16(wh))
				AddWav(d, R16(wh), ModRate(R16(wh + 2)), R16(wh + 6), R16(wh + 8) > 1 ? R16(wh + 8) : 0, usedIns[i + 1]);
		}
	}
	Put8(&b, (unsigned int)m->songLen);
	Put8(&b, 127);
	for (i = 0; i < 128; i++)
		Put8(&b, i < m->songLen ? rom[ordOfs + i] : 0);
	if (m->channels == 4)
		memcpy(tag, "M.K.", 4);
	else
		snprintf(tag, sizeof(tag), "%dCHN", m->channels);
	Put(&b, tag, 4);
	for (p = 0; p <= maxPat; p++)
	{
		ReadPatternV12(m, p, cells);
		for (i = 0; i < 64 * m->channels; i++)
		{
			const GmpCell* c = &cells[i];
			unsigned int per = Period(m, c->note);
			Put8(&b, (c->ins & 0xF0) | ((per >> 8) & 0x0F));
			Put8(&b, per & 0xFF);
			Put8(&b, ((c->ins & 0x0F) << 4) | (c->fx & 0x0F));
			Put8(&b, c->prm);
		}
	}
	for (i = 0; i < 31; i++)
	{
		unsigned long h, d, len;
		ModSample(m, i, &h, &d);
		len = R16(h);
		if (d == 0 || d + len > regEnd)
			len = 0;
		Put(&b, len ? &rom[d] : NULL, len);
		if (len & 1)
			Put8(&b, 0);
	}
	ok = SaveBuf(path, &b);
	free(b.d);
	free(cells);
	return ok;
}

static unsigned long XmRate(unsigned long b, int esz, int s)
{
	return (unsigned long)(8363.0 * pow(2.0, (SRel(b, esz, s) + SFine(b, esz, s) / 128.0) / 12.0) + 0.5);
}

static int WriteXM(const char* path, const char* title, const GmpModule* m)
{
	GmpCell** pats = (GmpCell**)calloc((size_t)m->numPats, sizeof(GmpCell*));
	unsigned char map[128] = { 0 }, slots[128];
	int i, p, r, c, ok = 1, numIns = 0, nch = (m->channels + 1) & ~1;
	unsigned long bank = (unsigned long)m->bank;
	Buf b = { 0 };

	if (pats == NULL)
		return 0;
	for (p = 0; p < m->numPats && ok; p++)
	{
		pats[p] = (GmpCell*)calloc((size_t)m->rows * (size_t)m->channels, sizeof(GmpCell));
		if (pats[p] == NULL || !ReadPatternV3(m, p, pats[p]))
			ok = 0;
		else
			for (i = 0; i < m->rows * m->channels; i++)
				map[pats[p][i].ins] = 1;
	}
	if (!ok)
	{
		for (p = 0; p < m->numPats; p++)
			free(pats[p]);
		free(pats);
		return 0;
	}
	map[0] = 0;					/*no instrument stays none*/
	for (i = 1; i < 128; i++)
		if (map[i])
		{
			slots[numIns] = (unsigned char)(i - 1);
			map[i] = (unsigned char)++numIns;
		}

	Put(&b, "Extended Module: ", 17);
	PutStr(&b, title, 20);
	Put8(&b, 0x1A);
	PutStr(&b, "GBA2MID", 20);
	Put16(&b, 0x0104);
	Put32(&b, 276);
	Put16(&b, (unsigned int)m->songLen);
	Put16(&b, 0);
	Put16(&b, (unsigned int)nch);
	Put16(&b, (unsigned int)m->numPats);
	Put16(&b, (unsigned int)numIns);
	Put16(&b, m->linear ? 1 : 0);
	Put16(&b, (unsigned int)m->speed);
	Put16(&b, (unsigned int)m->bpm);
	for (i = 0; i < 256; i++)
		Put8(&b, i < m->songLen ? rom[m->ordOfs + i] : 0);

	for (p = 0; p < m->numPats; p++)
	{
		size_t sizePos;
		Put32(&b, 9);
		Put8(&b, 0);
		Put16(&b, (unsigned int)m->rows);
		sizePos = b.len;
		Put16(&b, 0);
		for (r = 0; r < m->rows; r++)
			for (c = 0; c < nch; c++)
			{
				GmpCell none = { 0 };
				const GmpCell* x = c < m->channels ? &pats[p][r * m->channels + c] : &none;
				unsigned char ins = x->ins < 128 ? map[x->ins] : 0, fx = x->fx, prm = x->prm;
				unsigned char f = 0x80;
				switch (EventMap[fx])
				{
				case GBAMOD_EVENT_XM:
					break;
				case GBAMOD_EVENT_PORTA_UP:
				case GBAMOD_EVENT_PORTA_DOWN:
					/*Fx and Ex are fine and extra-fine slides on the row (x*4 or x): XM's E1x/E2x and X1x/X2x*/
					if (prm >= 0xE0)
					{
						unsigned char dir = EventMap[fx] == GBAMOD_EVENT_PORTA_UP ? 0x10 : 0x20;
						fx = prm >= 0xF0 ? 0x0E : 33;
						prm = (unsigned char)(dir | (prm & 0x0F));
					}
					break;
				default:
					fx = prm = 0;
					break;
				}
				if (x->note) f |= 1;
				if (ins) f |= 2;
				if (x->vol) f |= 4;
				if (fx) f |= 8;
				if (prm) f |= 16;
				Put8(&b, f);
				if (x->note) Put8(&b, x->note);
				if (ins) Put8(&b, ins);
				if (x->vol) Put8(&b, x->vol);
				if (fx) Put8(&b, fx);
				if (prm) Put8(&b, prm);
			}
		if (!b.fail)
			WriteLE16(&b.d[sizePos], (unsigned int)(b.len - sizePos - 2));
	}

	for (i = 0; i < numIns; i++)
	{
		int esz = m->bankEsz, sl = slots[i];
		unsigned long d = BankData(bank, 256, esz, sl);
		unsigned long len = SLen(bank, esz, sl), ls = SLoopStart(bank, esz, sl), ll = SLoopLen(bank, esz, sl), j;
		char nm[32];
		signed char prev = 0;
		int fine = SFine(bank, esz, sl), rel = SRel(bank, esz, sl);
		if (d + len > regEnd)
			len = 0;
		Put32(&b, 263);
		snprintf(nm, sizeof(nm), "Instrument %d", slots[i] + 1);
		PutStr(&b, nm, 22);
		Put8(&b, 0);
		Put16(&b, len ? 1 : 0);
		Put32(&b, 40);
		Put(&b, NULL, 96 + 48 + 48);
		Put(&b, NULL, 10);			/*no envelopes*/
		Put(&b, NULL, 4);			/*no vibrato*/
		Put16(&b, 0);				/*fadeout*/
		Put(&b, NULL, 22);
		if (len == 0)
		{
			emptyIns++;
			continue;
		}
		if (!(ll && ls + ll <= len))
			ls = ll = 0;
		Put32(&b, len);
		Put32(&b, ls);
		Put32(&b, ll);
		Put8(&b, SVol(bank, esz, sl));
		Put8(&b, (unsigned int)(fine & 0xFF));
		Put8(&b, ll ? 1 : 0);
		Put8(&b, 128);
		Put8(&b, (unsigned int)(rel & 0xFF));
		Put8(&b, 0);
		snprintf(nm, sizeof(nm), "sample_%08lX", OfsToPtr(d));
		PutStr(&b, nm, 22);
		for (j = 0; j < len; j++)
		{
			signed char v = (signed char)rom[d + j];
			Put8(&b, (unsigned char)(v - prev));
			prev = v;
		}
		AddWav(d, len, XmRate(bank, esz, sl), ls, ll, 1);
	}

	ok = SaveBuf(path, &b);
	free(b.d);
	for (p = 0; p < m->numPats; p++)
		free(pats[p]);
	free(pats);
	return ok;
}

/*Super Puzzle Fighter's 4-bit ADPCM, as its mixer decodes it: IMA's index and step tables, high
  nibble first, delta = (nibble & 7) * step / 4 (the sign in bit 3), a predictor that is not clamped,
  heard as predictor / 256 at full volume. Writes 2 * len unsigned 8-bit samples*/
static void DecodeAdpcm(const unsigned char* src, unsigned long len, unsigned char* out)
{
	static const int idxTab[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
	static const int stepTab[89] =
	{
		7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
		107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
		876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
		4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
		22385, 24623, 27086, 29794, 32767
	};
	long pred = 0;
	int index = 0;
	unsigned long i;
	for (i = 0; i < len * 2; i++)
	{
		int nib = i & 1 ? src[i / 2] & 15 : src[i / 2] >> 4, step = stepTab[index];
		long v, d = (long)(nib & 7) * step >> 2;
		index += idxTab[nib];
		if (index < 0) index = 0;
		if (index > 88) index = 88;
		pred += nib & 8 ? -d : d;
		v = pred >> 8;
		if (v < -128) v = -128;
		if (v > 127) v = 127;
		out[i] = (unsigned char)(v + 128);
	}
}

/*The samples as WAV files: those the modules play (folder "samples"), or the rest ("fx")*/
static int WriteWavs(const char* outPath, int wantUsed)
{
	const char* folder = wantUsed ? "samples" : "fx";
	char path[1200];
	int i, n = 0;
	for (i = 0; i < numWavs; i++)
	{
		const GmpWav* w = &wavs[i];
		unsigned char* buf;
		unsigned long j;
		if ((w->used != 0) != (wantUsed != 0))
			continue;
		buf = (unsigned char*)malloc(w->adpcm ? w->len * 2 : w->len);
		if (buf == NULL)
			continue;
		if (w->adpcm)
			DecodeAdpcm(&rom[w->ofs], w->len, buf);
		else
			for (j = 0; j < w->len; j++)
				buf[j] = rom[w->ofs + j] ^ 0x80;
		if (n == 0)
		{
			snprintf(path, sizeof(path), "%s/%s", outPath, folder);
			_mkdir(path);
		}
		snprintf(path, sizeof(path), "%s/%s/sample_%08lX.wav", outPath, folder, OfsToPtr(w->ofs));
		if (WriteWAV8(path, buf, w->adpcm ? w->len * 2 : w->len, w->rate, w->loopLen != 0, w->loopStart, w->loopStart + w->loopLen - 1))
			n++;
		free(buf);
	}
	return n;
}

/* ------------------------------------------------------------------------- */
/* The handler                                                               */
/* ------------------------------------------------------------------------- */

/*Slots of the bank (v2: 31, v3: 256) that a module plays: bit set for each 1-based instrument*/
static void UsedSlots(const GmpModule* m, unsigned char* used)
{
	int p, i;
	memset(used, 0, 128);
	if (m->ver == GBAMOD_VER_2)
	{
		GmpCell* cells = (GmpCell*)malloc(sizeof(GmpCell) * 64 * (size_t)m->channels);
		if (cells == NULL)
			return;
		for (p = 0; p < m->numPats; p++)
		{
			ReadPatternV12(m, p, cells);
			for (i = 0; i < 64 * m->channels; i++)
				used[cells[i].ins] = 1;
		}
		free(cells);
	}
	else if (m->ver == GBAMOD_VER_3)
	{
		GmpCell* cells = (GmpCell*)calloc((size_t)m->rows * (size_t)m->channels, sizeof(GmpCell));
		if (cells == NULL)
			return;
		for (p = 0; p < m->numPats; p++)
			if (ReadPatternV3(m, p, cells))
				for (i = 0; i < m->rows * m->channels; i++)
					used[cells[i].ins & 0x7F] = 1;
		free(cells);
	}
	used[0] = 0;
}

static int CmpUL(const void* a, const void* b)
{
	unsigned long x = *(const unsigned long*)a, y = *(const unsigned long*)b;
	return x < y ? -1 : x > y;
}

/*Pick a bank for every v2/v3 module: a bank with a sample in every slot the module plays. The game's
  code points at the real bank (a literal of its address), which tells it from structures that look
  like one a few bytes away; then v2 prefers the bank whose lengths match the module's headers, and
  both the bank with the most samples*/
static void ChooseBanks(GmpModule* mods, int numMods, const unsigned long* banks, const int* bankEsz, const int* bankN, int numBanks)
{
	int i, k, s;
	unsigned long* ptrs = (unsigned long*)malloc(sizeof(unsigned long) * (size_t)(numBanks ? numBanks : 1) * 2);
	unsigned char* refs = (unsigned char*)calloc((size_t)(numBanks ? numBanks : 1), 1);
	unsigned long o;
	if (ptrs == NULL || refs == NULL)
	{
		free(ptrs);
		free(refs);
		return;
	}
	for (k = 0; k < numBanks; k++)
	{
		ptrs[k * 2] = 0x08000000 + banks[k] - regStart;
		ptrs[k * 2 + 1] = OfsToPtr(banks[k]);
	}
	qsort(ptrs, (size_t)numBanks * 2, sizeof(unsigned long), CmpUL);
	for (o = regStart; o + 4 <= regEnd; o += 4)
	{
		unsigned long v = R32(o);
		if (v >= 0x08000000 && v < 0x0A000000 && bsearch(&v, ptrs, (size_t)numBanks * 2, sizeof(unsigned long), CmpUL))
			for (k = 0; k < numBanks; k++)
				if (v == 0x08000000 + banks[k] - regStart || v == OfsToPtr(banks[k]))
					refs[k] = 1;
	}
	free(ptrs);
	for (i = 0; i < numMods; i++)
	{
		GmpModule* m = &mods[i];
		unsigned char used[128];
		int best = -1, bestScore = -1;
		if (m->ver == GBAMOD_VER_1 || m->ownSamples)
			continue;
		UsedSlots(m, used);
		for (k = 0; k < numBanks; k++)
		{
			int ok = 1, score = bankN[k], have = 0, want = 0;
			for (s = 1; s < 128 && ok; s++)
				if (used[s] && (m->ver == GBAMOD_VER_2 ? s > 31 : 0))
					ok = 0;
				else if (used[s])
				{
					want++;
					have += SLen(banks[k], bankEsz[k], s - 1) != 0;
				}
			/*some songs (unused ones) play a slot or two the bank leaves empty*/
			if (!ok || have * 2 < want)
				continue;
			score += have * 1000;
			if (refs[k])
				score += 1000000;
			if (m->ver == GBAMOD_VER_2)
				for (s = 0; s < 31; s++)
					if (R16(banks[k] + s * 12UL) == R16(m->ofs + 0x16FC + s * 12UL))
						score += 300;
			if (score > bestScore)
			{
				bestScore = score;
				best = k;
			}
		}
		if (best >= 0)
		{
			m->bank = (long)banks[best];
			m->bankEsz = bankEsz[best];
		}
	}
	free(refs);
}

int GBAModPlayProc(const ConvContext* ctx)
{
	GmpModule* mods;
	unsigned long* banks = NULL;
	int* bankN = NULL, * bankEsz = NULL;
	int numMods, numBanks = 0, capBanks = 0, i, done = 0, smps = 0, fx = 0, sfxCount = 0;
	long sfxBank = -1;
	int sfxEsz = 20;
	unsigned long o;
	size_t k;

	rom = ctx->romData;
	regStart = ctx->part->hasFileOfs ? ctx->part->fileOfs : 0;
	regEnd = ctx->romSize;
	for (k = 0; k < ctx->rom->numParts; k++)
	{
		const GLPart* p = &ctx->rom->parts[k];
		if (p->hasFileOfs && p->fileOfs > regStart && p->fileOfs < regEnd)
			regEnd = p->fileOfs;
	}
	wavs = NULL;
	numWavs = capWavs = 0;
	SetEventMap();

	mods = (GmpModule*)calloc(GMP_MAX_MODS, sizeof(GmpModule));
	if (mods == NULL)
		return -1;
	numMods = FindModules(mods, GMP_MAX_MODS);
	if (numMods == 0)
	{
		printf("ERROR: no GBAModPlay modules found!\n");
		free(mods);
		return -1;
	}
	drvVers = mods[0].ver;
	printf("GBAModPlay version %d, %d module(s)\n", drvVers, numMods);

	/*the banks*/
	if (drvVers >= GBAMOD_VER_2)
	{
		int best = 0;
		for (o = regStart; o + 16 <= regEnd; o += 2)
		{
			int n;
			if ((o & 3) == 0 && R32(o) >= 2 && R32(o) <= 1024 && R32(o + 4) == 0 && !InModule(mods, numMods, o))
				for (n = 0; n < (drvVers == GBAMOD_VER_3 ? 2 : 1); n++)
				{
					int esz = drvVers == GBAMOD_VER_3 && n == 0 ? 24 : 20, c = SfxBankOk(o, esz, drvVers);
					if (c > best)
					{
						best = c;
						sfxBank = (long)o;
						sfxEsz = esz;
					}
				}
			if (drvVers == GBAMOD_VER_3 && (o & 3) != 0)
				continue;
			if (InModule(mods, numMods, o))
				continue;
			for (n = 0; n < (drvVers == GBAMOD_VER_3 ? 2 : 1); n++)
			{
				int esz = n ? 16 : 12, cnt;
				if (SVol(o, esz, 0) > 64)
					continue;
				cnt = drvVers == GBAMOD_VER_3 ? V3BankOk(o, esz) : V2BankOk(o);
				if (cnt == 0)
					continue;
				if (numBanks == capBanks)
				{
					int cap = capBanks ? capBanks * 2 : 64;
					unsigned long* nb = (unsigned long*)realloc(banks, sizeof(unsigned long) * (size_t)cap);
					int* nn = (int*)realloc(bankN, sizeof(int) * (size_t)cap);
					int* ne = (int*)realloc(bankEsz, sizeof(int) * (size_t)cap);
					if (nb) banks = nb;
					if (nn) bankN = nn;
					if (ne) bankEsz = ne;
					if (nb == NULL || nn == NULL || ne == NULL)
					{
						free(banks);
						free(bankN);
						free(bankEsz);
						free(mods);
						return -1;
					}
					capBanks = cap;
				}
				banks[numBanks] = o;
				bankEsz[numBanks] = esz;
				bankN[numBanks++] = cnt;
			}
		}
		sfxCount = best;
		ChooseBanks(mods, numMods, banks, bankEsz, bankN, numBanks);
	}

	for (i = 0; i < numMods; i++)
	{
		GmpModule* m = &mods[i];
		char path[1200], title[32];
		int ok;
		snprintf(title, sizeof(title), "Song %d", i + 1);
		snprintf(path, sizeof(path), "%s/song%d.%s", ctx->outPath, i + 1, m->ver == GBAMOD_VER_3 ? "xm" : "mod");
		if (m->ver != drvVers)
			printf("  WARNING: module %d is version %d\n", i + 1, m->ver);
		if (m->ver >= GBAMOD_VER_2 && !m->ownSamples && m->bank < 0)
		{
			printf("  %s (0x%08lX): no sample bank found - FAILED\n", title, OfsToPtr(m->ofs));
			continue;
		}
		emptyIns = 0;
		ok = m->ver == GBAMOD_VER_3 ? WriteXM(path, title, m) : WriteMOD(path, title, m);
		printf("  %s (0x%08lX): %s, %d channels, %d orders, %d patterns", title, OfsToPtr(m->ofs),
			m->ver == GBAMOD_VER_3 ? "XM" : "MOD", m->channels, m->songLen, m->numPats);
		if (m->bank >= 0)
			printf(", bank 0x%08lX", OfsToPtr((unsigned long)m->bank));
		if (emptyIns)
			printf(" (%d instrument(s) with no sample in the bank)", emptyIns);
		printf("%s\n", ok ? "" : " - FAILED");
		if (ok)
			done++;
	}

	/*every bank slot and sound effect no module plays goes to fx*/
	for (i = 0; i < numBanks; i++)
	{
		int s, slots = drvVers == GBAMOD_VER_3 ? 256 : 31, chosen = 0, j, esz = bankEsz[i];
		unsigned long b = banks[i];
		for (j = 0; j < numMods; j++)
			chosen |= mods[j].bank == (long)b && mods[j].bankEsz == esz;
		if (!chosen)
			continue;
		for (s = 0; s < slots; s++)
		{
			if (SLen(b, esz, s) == 0)
				continue;
			AddWav(BankData(b, slots, esz, s), SLen(b, esz, s), drvVers == GBAMOD_VER_3 ? XmRate(b, esz, s) : ModRate((unsigned int)SFine(b, esz, s)),
				SLoopStart(b, esz, s), SLoopLen(b, esz, s), 0);
		}
	}
	if (sfxBank >= 0)
	{
		unsigned long base = (unsigned long)sfxBank + 4 + (unsigned long)sfxCount * sfxEsz;
		/*v2 plays every effect at step index 194 of the module's table (7930 Hz in Aero); v3 entries
		  without a rate play at the mix rate (layouts 2 and 3 store it in the module, else 10512).
		  Games whose code passes the rate itself (Zapper, Super Puzzle Fighter) give it in the
		  gamelist as sfxRate; there an ADPCM nibble is one sample at that rate.*/
		unsigned long given = ctx->program->rate;
		unsigned long rate2 = (unsigned long)(R32(mods[0].ofs + 0x1C + 194 * 4) * 21024.0 / 4096.0 + 0.5);
		unsigned long mix = mods[0].hdrSize != 0x650 && R32(mods[0].ofs + 0x34) >= 4000 && R32(mods[0].ofs + 0x34) <= 48000 ?
			R32(mods[0].ofs + 0x34) : 10512;
		printf("Sound effect bank at 0x%08lX: %d effect(s)\n", OfsToPtr((unsigned long)sfxBank), sfxCount);
		for (i = 0; i < sfxCount; i++)
		{
			unsigned long e = (unsigned long)sfxBank + 4 + (unsigned long)i * sfxEsz, f = R32(e + 16);
			int w;
			if (given && sfxEsz != 24)
			{
				unsigned long rate = given;
				for (k = 0; k < ctx->program->numSamples; k++)
					if ((uint32_t)i >= ctx->program->samples[k].addr && (uint32_t)i <= ctx->program->samples[k].len)
						rate = ctx->program->samples[k].rate;
				w = AddWav(base + R32(e), R32(e + 4), rate, R16(e + 12), R16(e + 14), 0);
				if (w >= 0 && drvVers == GBAMOD_VER_3 && f == 1)
				{
					wavs[w].adpcm = 1;
					wavs[w].loopStart = wavs[w].loopLen = 0;
				}
			}
			else if (drvVers == GBAMOD_VER_2)
				w = AddWav(base + R32(e), R32(e + 4), rate2, R16(e + 12), R16(e + 14), 0);
			else if (sfxEsz == 24 || f > 1)
				w = AddWav(base + R32(e), R32(e + 4), f, R16(e + 12), R16(e + 14), 0);
			else
			{
				/*ADPCM: every nibble is played for two samples of the mix*/
				w = AddWav(base + R32(e), R32(e + 4), f ? mix / 2 : mix, f ? 0 : R16(e + 12), f ? 0 : R16(e + 14), 0);
				if (w >= 0 && f)
					wavs[w].adpcm = 1;
			}
		}
	}
	smps = WriteWavs(ctx->outPath, 1);
	fx = WriteWavs(ctx->outPath, 0);
	printf("%d module sample(s) written to samples, %d other sample(s) to fx\n", smps, fx);

	free(wavs);
	wavs = NULL;
	free(banks);
	free(bankN);
	free(bankEsz);
	free(mods);
	return done > 0 || fx > 0 ? 1 : 0;
}
