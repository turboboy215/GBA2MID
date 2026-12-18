/*Nintendo Software Technology (Mario vs. Donkey Kong)

  The sound driver of Mario vs. Donkey Kong (mvdk_technical_reference.md): a software mixer that
  plays FastTracker 2 modules converted to a compact format, plus sampled sound effects.
  A module keeps the XM header values and order list; its patterns are packed with an IT-style
  mask scheme, its instruments come from one shared bank through the module's instrument map,
  sample lengths are 24.8 fixed point, the 8xx effects moved to a pan column and each sample has
  an amplitude factor (x/64).

  The program gives the song table ("songTable", its u16 count word, then 12-byte entries
  {module, volume, voice map, flag}), the sound-effect table ("sfxTable", u32 count, then 28-byte
  entries) and the instrument bank ("instruments", 0x13C bytes each).

  Output: each song as a FastTracker 2 module songN.xm (as mvdk_tool.py xm does it: note - 12,
  121 = key off, above = note cut (EC0); the pan column -> 8xx (x4), or a volume-column pan when
  the cell has an effect; effects 17/18 -> X1x/X2x, 19-27 -> E0x-EEx; the keymap shifted by 12; the
  sample auto-vibrato on the instrument; the amplitude factor baked into the samples; key-offs on
  instruments without a volume envelope dropped, as the driver only starts a fadeout that does not
  run). The music samples as WAV at their C-4 rate in samples/, the sound effects as WAV in sfx/.

  Not in the XM: the song volume (75-200/128), the sound effects taking music voices.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "MVSDK.h"

#define MVSDK_INS_SIZE		0x13C
#define MVSDK_SMP_SIZE		0x30
#define MVSDK_MAX_CHANNELS	16

static unsigned char* rom;
static unsigned long romLen;
static int drvVers;
static unsigned long songTab, sfxTab, insBank;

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

static void SetEventMap(void)
{
	int c;
	memset(EventMap, 0, sizeof(EventMap));
	MVSDK_NOTE_MIN = 1;
	MVSDK_NOTE_MAX = 120;
	MVSDK_NOTE_OFF = 121;
	for (c = 0x00; c <= 0x0F; c++)
		EventMap[c] = MVSDK_EVENT_XM;
	EventMap[0x17] = MVSDK_EVENT_EXTRA_FINE_UP;
	EventMap[0x18] = MVSDK_EVENT_EXTRA_FINE_DOWN;
	for (c = 0x19; c <= 0x27; c++)
		EventMap[c] = MVSDK_EVENT_EXTENDED;
}

/*Copy a ROM string (up to a 0 byte) and pad it with spaces*/
static void PadString(unsigned char* out, unsigned long src, int n)
{
	int i, end = 0;
	for (i = 0; i < n; i++)
	{
		int c = end ? 0 : (int)U8(src + i);
		if (c == 0)
			end = 1;
		out[i] = (unsigned char)(end ? ' ' : c);
	}
}

/*Safe file-name part of a ROM string*/
static void SafeName(char* out, size_t size, unsigned long src, int n)
{
	size_t k = 0;
	int i, under = 0;
	for (i = 0; i < n && k + 1 < size; i++)
	{
		int c = (int)U8(src + i);
		if (c == 0)
			break;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')
		{
			out[k++] = (char)c;
			under = 0;
		}
		else if (!under && k > 0)
		{
			out[k++] = '_';
			under = 1;
		}
	}
	while (k > 0 && out[k - 1] == '_')
		k--;
	out[k] = '\0';
	if (k == 0)
		snprintf(out, size, "noname");
}

/*----------------------------------------------------------------------------------------------
  Output buffer*/
static unsigned char* buf;
static unsigned long bufLen, bufCap;

static void Put(const void* d, unsigned long n)
{
	if (bufLen + n > bufCap)
	{
		unsigned long cap = bufCap ? bufCap : 65536;
		unsigned char* bigger;
		while (cap < bufLen + n)
			cap *= 2;
		bigger = (unsigned char*)realloc(buf, cap);
		if (bigger == NULL)
			return;
		buf = bigger;
		bufCap = cap;
	}
	memcpy(buf + bufLen, d, n);
	bufLen += n;
}

static void Put8(int v)
{
	unsigned char b = (unsigned char)v;
	Put(&b, 1);
}

static void Put16(unsigned int v)
{
	unsigned char b[2];
	WriteLE16(b, v);
	Put(b, 2);
}

static void Put32(unsigned long v)
{
	unsigned char b[4];
	WriteLE32(b, v);
	Put(b, 4);
}

/*----------------------------------------------------------------------------------------------
  Patterns*/
typedef struct
{
	int mask, note, ins, vol, pan, cmd, par;
} MvLast;

typedef struct
{
	int has, mask, note, ins, vol, pan, cmd, par;		/*-1: not in the cell*/
} MvCell;

/*Decode one packed row (as musReadRow); returns the address after it*/
static unsigned long ReadRow(unsigned long a, MvLast* last, MvCell* row)
{
	int ch;
	for (ch = 0; ch < MVSDK_MAX_CHANNELS; ch++)
		row[ch].has = 0;
	while (Ok(a, 1))
	{
		int b = (int)U8(a++), mask;
		MvLast* L;
		MvCell* c;
		if (b == 0)
			break;
		ch = (b & 0x3F) - 1;
		if (ch < 0 || ch >= MVSDK_MAX_CHANNELS)
			continue;
		L = &last[ch];
		c = &row[ch];
		if (b & 0x80)
			L->mask = (int)U8(a++);
		mask = L->mask;
		c->has = 1;
		c->mask = mask;
		c->note = c->ins = c->vol = c->pan = c->cmd = c->par = -1;
		if (mask & 0x02)
			c->ins = L->ins = (int)U8(a++);
		else if (mask & 0x20)
			c->ins = L->ins;
		if (mask & 0x04)
		{
			c->vol = L->vol = (int)U8(a);
			c->pan = L->pan = (int)U8(a + 1);
			a += 2;
		}
		else if (mask & 0x40)
		{
			c->vol = L->vol;
			c->pan = L->pan;
		}
		if (mask & 0x08)
		{
			c->cmd = L->cmd = (int)U8(a);
			c->par = L->par = (int)U8(a + 1);
			a += 2;
		}
		else if (mask & 0x80)
		{
			c->cmd = L->cmd;
			c->par = L->par;
		}
		if (mask & 0x01)
			c->note = L->note = (int)U8(a++);
		else if (mask & 0x10)
			c->note = L->note;
	}
	return a;
}

/*Round x/64 half to even (as Python's round)*/
static int RoundDiv64(long n)
{
	long q = n >= 0 ? n / 64 : -((-n + 63) / 64), r = n - q * 64;
	if (2 * r > 64 || (2 * r == 64 && (q & 1)))
		q++;
	return (int)q;
}

/*----------------------------------------------------------------------------------------------
  XM*/
static int ConvertSong(int num, const char* outPath, int* keyoffsOut, int* droppedOut)
{
	unsigned long e = songTab + 4 + 12UL * num, m = Ptr(e), insOfs[128];
	int songLen, restart, nch, npat, nins, speed, bpm, p, k, ch;
	int cur[MVSDK_MAX_CHANNELS], keyoffs = 0, dropped = 0;
	unsigned char str[32];
	char fileName[1100];
	FILE* f;
	int ok;

	if (!Ok(m, 0x284))
		return 0;
	songLen = (int)U16(m + 0x34);
	restart = (int)U16(m + 0x36);
	nch = (int)U16(m + 0x38);
	npat = (int)U16(m + 0x3A);
	nins = (int)U16(m + 0x3C);
	speed = (int)U16(m + 0x3E);
	bpm = (int)U16(m + 0x40);
	if (nch < 1 || nch > MVSDK_MAX_CHANNELS || nins > 128 || !Ok(m + 0x284, 8UL * npat))
		return 0;
	nch += nch & 1;		/*FT2 wants an even channel count*/
	for (k = 0; k < nins; k++)
		insOfs[k] = insBank + MVSDK_INS_SIZE * (unsigned long)(short)U16(m + 0x144 + 2 * k);

	bufLen = 0;
	Put("Extended Module: ", 17);
	PadString(str, m, 20);
	Put(str, 20);
	Put8(0x1A);
	Put("MvDK driver->XM     ", 20);
	Put16(0x0104);
	Put32(276);
	Put16(songLen);
	Put16(restart);
	Put16(nch);
	Put16(npat);
	Put16(nins);
	Put16(1);		/*linear frequencies*/
	Put16(speed);
	Put16(bpm);
	Put(&rom[m + 0x44], 256);

	/*patterns*/
	memset(cur, 0, sizeof(cur));
	for (p = 0; p < npat; p++)
	{
		unsigned long a = m + U32(m + 0x288 + 8UL * p), rows = U32(m + 0x284 + 8UL * p), r, start, sizePos;
		MvLast last[MVSDK_MAX_CHANNELS];
		MvCell row[MVSDK_MAX_CHANNELS];

		memset(last, 0, sizeof(last));
		Put32(9);
		Put8(0);
		Put16((unsigned int)rows);
		sizePos = bufLen;
		Put16(0);
		start = bufLen;
		for (r = 0; r < rows; r++)
		{
			a = ReadRow(a, last, row);
			for (ch = 0; ch < nch; ch++)
			{
				int note = 0, insn = 0, vol = 0, fx = 0, par = 0, bits;
				MvCell c;
				if (ch < MVSDK_MAX_CHANNELS)
					c = row[ch];
				else
					c.has = 0;
				if (c.has)
				{
					if (c.ins >= 0)
						cur[ch] = c.ins;
					if (c.note == (int)MVSDK_NOTE_OFF && cur[ch] > 0 && cur[ch] <= nins &&
						!(U8(insOfs[cur[ch] - 1] + 0x94 + 0x35) & 1))
					{
						/*FT2 cuts such a note at the key-off; the driver only starts a fadeout that
						  advances on rows with cells: drop it, so it sounds like the game*/
						keyoffs++;
						c.note = -1;
					}
					if (c.note >= 0)
					{
						if (c.note == (int)MVSDK_NOTE_OFF)
							note = 97;
						else if (c.note > (int)MVSDK_NOTE_OFF)
						{
							note = 0;
							fx = 0xE;		/*note cut -> EC0*/
							par = 0xC0;
						}
						else
							note = c.note - 12 < 1 ? 1 : c.note - 12 > 96 ? 96 : c.note - 12;
					}
					if (c.ins >= 0)
						insn = c.ins;
					if (c.vol >= 0)
						vol = c.vol;
					if (c.cmd >= 0 && (c.cmd != 0 || c.par != 0))
					{
						switch (EventMap[c.cmd])
						{
						case MVSDK_EVENT_XM:
							fx = c.cmd;
							par = c.par;
							break;
						case MVSDK_EVENT_EXTRA_FINE_UP:
						case MVSDK_EVENT_EXTRA_FINE_DOWN:
							fx = 33;
							par = (EventMap[c.cmd] == MVSDK_EVENT_EXTRA_FINE_UP ? 0x10 : 0x20) | (c.par & 15);
							break;
						case MVSDK_EVENT_EXTENDED:
							fx = 0xE;
							par = ((c.cmd - 0x19) << 4) | (c.par & 15);
							break;
						default:
							fx = c.cmd;		/*meaning unknown: kept*/
							par = c.par;
							break;
						}
					}
					if (c.pan >= 0 && c.pan < 0x80)
					{
						int pv = c.pan * 4 > 255 ? 255 : c.pan * 4;
						if (fx == 0 && par == 0)
						{
							fx = 8;
							par = pv;
						}
						else if (vol == 0)
							vol = 0xC0 | (pv >> 4);
						else
							dropped++;
					}
				}
				bits = (note ? 1 : 0) | (insn ? 2 : 0) | (vol ? 4 : 0) | (fx ? 8 : 0) | (par ? 16 : 0);
				Put8(0x80 | bits);
				if (bits & 1)
					Put8(note);
				if (bits & 2)
					Put8(insn);
				if (bits & 4)
					Put8(vol);
				if (bits & 8)
					Put8(fx);
				if (bits & 16)
					Put8(par);
			}
		}
		WriteLE16(buf + sizePos, (unsigned int)(bufLen - start));
	}

	/*instruments*/
	for (k = 0; k < nins; k++)
	{
		unsigned long I = insOfs[k], smp = Ptr(I + 0x138), s;
		int nsmp = (int)U16(I + 0x18), n, i;
		unsigned long hdrSize = nsmp > 0 ? 263 : 29;

		Put32(hdrSize);
		PadString(str, I, 22);
		Put(str, 22);
		Put8(0);
		Put16(nsmp);
		if (nsmp > 0)
		{
			unsigned long v = I + 0x94, pn = I + 0xE4, s0 = smp;
			int vt = (int)U8(s0 + 0x28);
			Put32(40);
			for (n = 0; n < 96; n++)
				Put8((int)U8(I + 0x1C + n + 11));		/*XM note n+1 = driver note n+13*/
			for (i = 0; i < 48; i++)
				Put8((int)U8(v + i));
			for (i = 0; i < 48; i++)
				Put8((int)U8(pn + i));
			Put8((int)U8(v + 0x30));
			Put8((int)U8(pn + 0x30));
			Put8((int)U8(v + 0x31));
			Put8((int)U8(v + 0x33));
			Put8((int)U8(v + 0x34));
			Put8((int)U8(pn + 0x31));
			Put8((int)U8(pn + 0x33));
			Put8((int)U8(pn + 0x34));
			Put8((int)U8(v + 0x35));
			Put8((int)U8(pn + 0x35));
			Put8(vt <= 2 ? vt : 0);
			Put8(vt <= 2 ? (int)U8(s0 + 0x2B) : 0);
			Put8(vt <= 2 ? (int)U8(s0 + 0x2A) : 0);
			Put8(vt <= 2 ? (int)U8(s0 + 0x29) : 0);
			Put16(U16(I + 0x134));
			Put16(0);
			for (i = 0; i < 20; i++)
				Put8(0);
		}
		/*sample headers, then the data (delta-coded, the amplitude factor applied)*/
		for (n = 0; n < nsmp; n++)
		{
			unsigned long sh = smp + MVSDK_SMP_SIZE * (unsigned long)n, len = U32(sh) >> 8;
			int lt = (int)U8(sh + 0xF), pan = (int)U8(sh + 0x10), ipan = (int)U8(I + 0x17);
			lt = lt <= 2 ? lt : 0;
			pan = pan < 0x80 ? pan : 32;
			if (ipan & 0x80)
				pan = ipan & 0x7F;
			Put32(len);
			Put32(lt ? U32(sh + 4) >> 8 : 0);
			Put32(lt ? U32(sh + 8) >> 8 : 0);
			Put8((int)U8(sh + 0xC));
			Put8((int)U8(sh + 0xE));
			Put8(lt);
			Put8(pan * 4 > 255 ? 255 : pan * 4);
			Put8((int)U8(sh + 0x11));
			Put8(0);
			PadString(str, sh + 0x12, 22);
			Put(str, 22);
		}
		for (n = 0; n < nsmp; n++)
		{
			unsigned long sh = smp + MVSDK_SMP_SIZE * (unsigned long)n, len = U32(sh) >> 8, d = Ptr(sh + 0x2C);
			int amp = (int)U8(sh + 0xD), prev = 0;
			if (!Ok(d, len))
				len = 0;
			for (s = 0; s < len; s++)
			{
				int x = RoundDiv64((long)(signed char)rom[d + s] * amp);
				x = x < -128 ? -128 : x > 127 ? 127 : x;
				Put8((x - prev) & 0xFF);
				prev = x;
			}
		}
	}

	snprintf(fileName, sizeof(fileName), "%s/song%d.xm", outPath, num + 1);
	if ((f = OpenOutFile(fileName)) == NULL)
		return -1;
	ok = fwrite(buf, 1, bufLen, f) == bufLen;
	fclose(f);
	*keyoffsOut += keyoffs;
	*droppedOut += dropped;
	return ok ? 1 : -1;
}

/*----------------------------------------------------------------------------------------------
  WAV*/
static int WriteSigned8(const char* fileName, unsigned long data, unsigned long len, unsigned long rate, int loop, unsigned long ls, unsigned long le)
{
	unsigned char* tmp = (unsigned char*)malloc(len ? len : 1);
	unsigned long i;
	int ok;
	if (tmp == NULL)
		return 0;
	for (i = 0; i < len; i++)
		tmp[i] = rom[data + i] ^ 0x80;
	ok = WriteWAV8(fileName, tmp, len, rate, loop, ls, le > 0 ? le - 1 : 0);
	free(tmp);
	return ok;
}

/*Every music sample used by a song (once), at its C-4 rate*/
static int DumpMusicSamples(const char* samplePath, int numSongs)
{
	unsigned long* seen = NULL;
	int numSeen = 0, capSeen = 0, wavs = 0, s, k, n;

	for (s = 0; s < numSongs; s++)
	{
		unsigned long m = Ptr(songTab + 4 + 12UL * s);
		int nins = (int)U16(m + 0x3C);
		for (k = 0; k < nins && k < 128; k++)
		{
			int idx = (short)U16(m + 0x144 + 2 * k);
			unsigned long I = insBank + MVSDK_INS_SIZE * (unsigned long)idx, smp = Ptr(I + 0x138);
			int nsmp = (int)U16(I + 0x18);
			for (n = 0; n < nsmp; n++)
			{
				unsigned long sh = smp + MVSDK_SMP_SIZE * (unsigned long)n, len = U32(sh) >> 8, d = Ptr(sh + 0x2C);
				unsigned long ls = U32(sh + 4) >> 8, le = (U32(sh + 4) + U32(sh + 8)) >> 8;
				int i, dup = 0, loop = U8(sh + 0xF) != 0;
				double rate = 8363.0 * pow(2.0, ((signed char)U8(sh + 0x11) + (signed char)U8(sh + 0xE) / 128.0) / 12.0);
				char name[64], fileName[1100];
				if (len <= 1 || !Ok(d, len))
					continue;
				for (i = 0; i < numSeen && !dup; i++)
					dup = seen[i] == sh;
				for (i = 0; i < numSeen && !dup; i++)
				{
					unsigned long o = seen[i];
					dup = Ptr(o + 0x2C) == d && U32(o) == U32(sh) && U32(o + 4) == U32(sh + 4) && U32(o + 8) == U32(sh + 8);
				}
				if (dup)
					continue;
				if (numSeen >= capSeen)
				{
					unsigned long* bigger;
					capSeen = capSeen ? capSeen * 2 : 256;
					bigger = (unsigned long*)realloc(seen, capSeen * sizeof(unsigned long));
					if (bigger == NULL)
						break;
					seen = bigger;
				}
				seen[numSeen++] = sh;
				SafeName(name, sizeof(name), sh + 0x12, 22);
				snprintf(fileName, sizeof(fileName), "%s/ins%03d_%d_%s.wav", samplePath, idx, n, name);
				wavs += WriteSigned8(fileName, d, len, (unsigned long)floor(rate + 0.5), loop, ls, le);
			}
		}
	}
	free(seen);
	return wavs;
}

static int DumpSfx(const char* sfxPath)
{
	unsigned long count = U32(sfxTab), i;
	int wavs = 0;
	for (i = 0; i < count && Ok(sfxTab + 4 + 28 * i, 28); i++)
	{
		unsigned long x = sfxTab + 4 + 28 * i, len = U32(x), d = Ptr(x + 4), rate = U32(x + 8);
		unsigned long ls = U32(x + 0x14), le = U32(x + 0x18);
		char name[64], fileName[1100];
		unsigned long np = Ptr(x + 0xC);
		if (len <= 1 || !Ok(d, len) || rate == 0)
			continue;		/*1-byte entries: "stop the looping sound" commands*/
		if (np < romLen)
			SafeName(name, sizeof(name), np, 32);
		else
			snprintf(name, sizeof(name), "noname");
		snprintf(fileName, sizeof(fileName), "%s/sfx%lu_%s.wav", sfxPath, i + 1, name);
		wavs += WriteSigned8(fileName, d, len, rate, ls != 0 || le != len, ls, le);
	}
	return wavs;
}

int MVSDKProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	char samplePath[1100], sfxPath[1100];
	int i, numSongs, songs = 0, keyoffs = 0, dropped = 0, err = 0, wavs, sfx;

	rom = ctx->romData;
	romLen = ctx->romSize;
	drvVers = MVSDK_VER_MVDK;
	songTab = ROMPtrToOfs(program->songTable);
	sfxTab = ROMPtrToOfs(program->sfxTable);
	insBank = ROMPtrToOfs(program->instruments);
	numSongs = (int)U16(songTab);
	if (!Ok(songTab, 4 + 12UL * numSongs) || !Ok(sfxTab, 4) || !Ok(insBank, MVSDK_INS_SIZE) || numSongs == 0)
	{
		printf("ERROR: MvDK sound tables are not valid!\n");
		return -1;
	}
	SetEventMap();

	buf = NULL;
	bufLen = bufCap = 0;
	for (i = 0; i < numSongs; i++)
	{
		int r = ConvertSong(i, ctx->outPath, &keyoffs, &dropped);
		if (r > 0)
			songs++;
		else if (r < 0)
			err = 1;
	}
	free(buf);
	buf = NULL;

	snprintf(samplePath, sizeof(samplePath), "%s/samples", ctx->outPath);
	_mkdir(samplePath);
	wavs = DumpMusicSamples(samplePath, numSongs);
	snprintf(sfxPath, sizeof(sfxPath), "%s/sfx", ctx->outPath);
	_mkdir(sfxPath);
	sfx = DumpSfx(sfxPath);

	printf("MvDK: %d song(s) as XM, %d sample(s), %d sound effect(s) as WAV\n", songs, wavs, sfx);
	if (keyoffs > 0 || dropped > 0)
		printf("MvDK: %d key-off(s) on instruments without a volume envelope removed, %d pan value(s) dropped\n", keyoffs, dropped);
	return err ? -1 : (songs > 0);
}
