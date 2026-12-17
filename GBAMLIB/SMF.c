/*Nintendo R&D1 MIDI sound driver: WarioWare, Inc. / Made in Wario, Rhythm Tengoku
  (ww_technical_reference.md).

  The music and the sound effects are Standard MIDI Files stored unchanged in the ROM, played
  through 16 or more instrument banks of sampled ('A', 'F') and Game Boy PSG ('P', 'Q')
  instruments, drum maps ('R': key -> instrument) and key splits ('S': key -> key map ->
  instrument). A song-table entry (20 bytes) holds the MIDI file, the bank and the volume.

  Output, like the other engines: songN.mid for each song-table entry, the samples as WAV in
  samples/, and one SoundFont whose bank numbers are the driver's banks.

  MIDI: the files are rewritten the way the driver reads them. Track k drives channel k (the
  status bytes' channels are ignored), so every channel event moves to channel k (10 and up
  move one further, skipping the General MIDI drum channel). Each track starts with bank select
  (the song's bank), program 0, a pitch-bend range of 2 and the driver's default volume 100.
  The driver's own controllers become MIDI ones where they can: CC20 (bend range) -> RPN 0;
  CC1 is kept only while the channel's LFO (CC22) is vibrato. Volume (with the song volume),
  expression and velocity are linear in the driver and go through the sqrt map, as for MP2K.
  Dropped: CC14/16 (game variables), the LFO speed/delay (21, 26), priority (33), the effect
  bus, filter sweep and echo (72-81), random pitch and keys (82-84) and the SysEx set-ups.

  Not reproduced (yet): the integer-Hz key table's detuning, the echo, the filter, random
  pitch/keys, tremolo and auto-pan LFOs.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "SMF.h"
#include "SF2.h"

#define SMF_MAX_BANKS	256
#define SMF_FRAME_HZ	59.7275
#define SMF_FULL_ENV	0x7F0000UL
#define SMF_PSG_AMP		12192		/*a full PSG note against a full-scale 8-bit sample: (vol >> 3) x 1.5 of 15 at +-120 vs +-127 x 4*/
#define SMF_MAX_SAMPLES	4096

static unsigned char* rom;
static unsigned long romLen;

static unsigned long bankOfs[SMF_MAX_BANKS];	/*file offset of each bank's pointer array, 0 = none*/
static int bankLen[SMF_MAX_BANKS];
static int numBanks;
static int bankUsed[SMF_MAX_BANKS];
static unsigned char keyUsed[SMF_MAX_BANKS][128][16];	/*keys played per bank and program (for the drum maps)*/

/*SoundFont samples made so far (sample header offset or PSG key -> SoundFont sample)*/
static unsigned long smpKey[SMF_MAX_SAMPLES];
static int smpIndex[SMF_MAX_SAMPLES];
static int numSmp;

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

/*ROM pointer at ofs -> file offset, 0 if not a pointer into the ROM*/
static unsigned long PtrAt(unsigned long ofs)
{
	unsigned long p;
	if (ofs + 4 > romLen)
		return 0;
	p = ReadLE32(&rom[ofs]);
	if (p < 0x08000000 || p >= 0x08000000 + romLen)
		return 0;
	return p - 0x08000000;
}

/*Sample header (24 bytes: length, rate, root key, loop start, loop end, PCM pointer) check*/
static int SampleValid(unsigned long hdr)
{
	unsigned long length, rate, root, ls, le, pcm;
	if (hdr == 0 || hdr + 24 > romLen)
		return 0;
	length = ReadLE32(&rom[hdr]);
	rate = ReadLE32(&rom[hdr + 4]);
	root = ReadLE32(&rom[hdr + 8]);
	ls = ReadLE32(&rom[hdr + 12]);
	le = ReadLE32(&rom[hdr + 16]);
	pcm = PtrAt(hdr + 20);
	if (length == 0 || length > romLen || rate < 500 || rate > 100000 || root > 127 || pcm == 0 ||
		pcm + length > romLen || le > length || ls > le)
		return 0;
	return 1;
}

/*Instrument type at ofs ('A', 'F', 'P', 'Q', 'R', 'S'), 0 if none or invalid*/
static int InstType(unsigned long ofs)
{
	int t;
	if (ofs == 0 || ofs + 12 > romLen)
		return 0;
	t = rom[ofs];
	switch (t)
	{
	case 'A':
	case 'F':
		return ofs + 0x20 <= romLen && SampleValid(PtrAt(ofs + 4)) ? t : 0;
	case 'P':
	case 'Q':
		return ofs + 0x24 <= romLen ? t : 0;
	case 'R':
	case 'S':
		return t;
	default:
		return 0;
	}
}

/*----------------------------------------------------------------------------------------------
  MIDI*/
static unsigned char* out;
static unsigned long outLen, outCap;

static int OutByte(int b)
{
	if (outLen >= outCap)
	{
		unsigned long cap = outCap ? outCap * 2 : 65536;
		unsigned char* bigger = (unsigned char*)realloc(out, cap);
		if (bigger == NULL)
			return 0;
		out = bigger;
		outCap = cap;
	}
	out[outLen++] = (unsigned char)b;
	return 1;
}

static int OutVarLen(unsigned long v)
{
	unsigned char b[5];
	int n = 0;
	b[n++] = (unsigned char)(v & 0x7F);
	while ((v >>= 7) != 0 && n < 5)
		b[n++] = (unsigned char)(0x80 | (v & 0x7F));
	while (n > 0)
		if (!OutByte(b[--n]))
			return 0;
	return 1;
}

static unsigned long outTime;	/*time of the last event written to the current track*/

static int OutEvent(unsigned long time, const unsigned char* data, int len)
{
	int i;
	if (!OutVarLen(time - outTime))
		return 0;
	outTime = time;
	for (i = 0; i < len; i++)
		if (!OutByte(data[i]))
			return 0;
	return 1;
}

static int OutCtrl(unsigned long time, int chan, int ctrl, int value)
{
	unsigned char e[3];
	e[0] = (unsigned char)(0xB0 | chan);
	e[1] = (unsigned char)ctrl;
	e[2] = (unsigned char)(value < 0 ? 0 : value > 127 ? 127 : value);
	return OutEvent(time, e, 3);
}

static int OutBendRange(unsigned long time, int chan, int range)
{
	return OutCtrl(time, chan, 101, 0) && OutCtrl(time, chan, 100, 0) &&
		OutCtrl(time, chan, 6, range) && OutCtrl(time, chan, 38, 0);
}

static int ReadVarLen(unsigned long* pos, unsigned long end, unsigned long* value)
{
	unsigned long v = 0;
	int n;
	for (n = 0; n < 4; n++)
	{
		int c;
		if (*pos >= end)
			return 0;
		c = rom[(*pos)++];
		v = (v << 7) | (c & 0x7F);
		if (!(c & 0x80))
		{
			*value = v;
			return 1;
		}
	}
	return 0;
}

/*Driver channel (= track index) -> MIDI channel, skipping channel 9 (General MIDI drums)*/
static int MidiChannel(int track)
{
	return (track < 9 ? track : track + 1) & 15;
}

/*Rewrite one track; returns 1, 0 if the track is broken (written up to the error)*/
static int ConvertTrack(unsigned long pos, unsigned long end, int track, int bank, int songVol)
{
	int chan = MidiChannel(track);
	int status = 0, lfoType = 0, modDepth = 0, prog = 0;
	unsigned long time = 0, delta;
	int ok = 1;
	unsigned char e[8];

	outTime = 0;
	ok &= OutCtrl(0, chan, 0, bank > 127 ? 127 : bank);
	ok &= OutCtrl(0, chan, 32, 0);
	e[0] = (unsigned char)(0xC0 | chan);
	e[1] = 0;
	ok &= OutEvent(0, e, 2);
	ok &= OutBendRange(0, chan, 2);
	ok &= OutCtrl(0, chan, 7, MidiLevel(100 * songVol / 127));
	ok &= OutCtrl(0, chan, 10, 64);
	if (!ok)
		return -1;

	while (pos < end)
	{
		int c, hi;
		if (!ReadVarLen(&pos, end, &delta))
			return 0;
		time += delta;
		if (pos >= end)
			return 0;
		c = rom[pos];
		if (c & 0x80)
		{
			pos++;
			if (c < 0xF0)
				status = c;
		}
		else if (status == 0)
			return 0;
		else
			c = status;

		if (c == 0xFF)
		{
			unsigned long len, i;
			int type;
			if (pos >= end)
				return 0;
			type = rom[pos++];
			if (!ReadVarLen(&pos, end, &len) || pos + len > end)
				return 0;
			if (type == 0x2F)
				break;
			e[0] = 0xFF;
			e[1] = (unsigned char)type;
			ok &= OutEvent(time, e, 2);
			ok &= OutVarLen(len);
			for (i = 0; i < len; i++)
				ok &= OutByte(rom[pos + i]);
			pos += len;
		}
		else if (c == 0xF0 || c == 0xF7)
		{
			unsigned long len;
			if (!ReadVarLen(&pos, end, &len) || pos + len > end)
				return 0;
			pos += len;		/*the driver's own effect and scale set-ups*/
		}
		else if (c >= 0xF0)
			return 0;
		else
		{
			int d1, d2 = 0;
			hi = c & 0xF0;
			if (pos >= end)
				return 0;
			d1 = rom[pos++] & 0x7F;
			if (hi != 0xC0 && hi != 0xD0)
			{
				if (pos >= end)
					return 0;
				d2 = rom[pos++] & 0x7F;
			}
			switch (hi)
			{
			case 0x80:
			case 0x90:
				e[0] = (unsigned char)(hi | chan);
				e[1] = (unsigned char)d1;
				e[2] = (unsigned char)(hi == 0x90 ? MidiLevel(d2) : d2);
				if (hi == 0x90 && d2 > 0 && e[2] == 0)
					e[2] = 1;
				if (hi == 0x90 && d2 > 0 && bank < SMF_MAX_BANKS)
					keyUsed[bank][prog][d1 >> 3] |= (unsigned char)(1 << (d1 & 7));
				ok &= OutEvent(time, e, 3);
				break;
			case 0xA0:
			case 0xD0:
				break;		/*skipped by the driver*/
			case 0xC0:
				prog = d1;
				/*fall through*/
			case 0xE0:
				e[0] = (unsigned char)(hi | chan);
				e[1] = (unsigned char)d1;
				e[2] = (unsigned char)d2;
				ok &= OutEvent(time, e, hi == 0xC0 ? 2 : 3);
				break;
			case 0xB0:
				switch (d1)
				{
				case 1:
					modDepth = d2;
					if (lfoType == 0)
						ok &= OutCtrl(time, chan, 1, d2);
					break;
				case 7:
					ok &= OutCtrl(time, chan, 7, MidiLevel(d2 * songVol / 127));
					break;
				case 11:
					ok &= OutCtrl(time, chan, 11, MidiLevel(d2));
					break;
				case 20:
					ok &= OutBendRange(time, chan, d2);
					break;
				case 22:
					if (d2 != lfoType && modDepth != 0)
						ok &= OutCtrl(time, chan, 1, d2 == 0 ? modDepth : 0);
					lfoType = d2;
					break;
				case 0: case 32: case 13: case 14: case 16: case 21: case 26: case 33:
				case 72: case 73: case 74: case 75: case 76: case 77: case 78: case 79:
				case 80: case 81: case 82: case 83: case 84:
					break;
				default:
					ok &= OutCtrl(time, chan, d1, d2);
					break;
				}
				break;
			}
		}
		if (!ok)
			return -1;
	}
	return 1;
}

static int ConvertSong(unsigned long entryOfs, int songNum, const char* outPath)
{
	unsigned long midi, hdrLen, pos, w, i;
	int numTracks, division, bank, songVol, t, broken = 0, written = 0;
	char fileName[1100];
	FILE* f;

	midi = PtrAt(entryOfs);
	if (midi == 0 || midi + 14 > romLen || memcmp(&rom[midi], "MThd", 4) != 0)
		return 0;
	w = ReadLE32(&rom[entryOfs + 4]);
	bank = (int)((w >> 5) & 0x3FF);
	songVol = (int)((w >> 15) & 0x7F);
	if (bank < SMF_MAX_BANKS)
		bankUsed[bank] = 1;
	hdrLen = ReadBE32(&rom[midi + 4]);
	numTracks = ReadBE16(&rom[midi + 10]);
	division = ReadBE16(&rom[midi + 12]);
	pos = midi + 8 + hdrLen;

	outLen = 0;
	/*Header (track count patched below)*/
	for (i = 0; i < 14; i++)
		OutByte(rom[midi + i]);
	out[8] = 0;
	out[9] = 1;			/*format 1*/
	WriteBE32(&out[4], 6);
	WriteBE16(&out[12], (unsigned int)division);

	for (t = 0; t < numTracks && t < 16; t++)
	{
		unsigned long len, start;
		int r;
		if (pos + 8 > romLen || memcmp(&rom[pos], "MTrk", 4) != 0)
			break;
		len = ReadBE32(&rom[pos + 4]);
		if (len > romLen - pos - 8)
			break;
		if (!OutByte('M') || !OutByte('T') || !OutByte('r') || !OutByte('k') || !OutByte(0) || !OutByte(0) ||
			!OutByte(0) || !OutByte(0))
			return -1;
		start = outLen;
		r = ConvertTrack(pos + 8, pos + 8 + len, t, bank, songVol);
		if (r < 0)
			return -1;
		if (r == 0)
			broken = 1;
		if (!OutVarLen(0) || !OutByte(0xFF) || !OutByte(0x2F) || !OutByte(0))
			return -1;
		WriteBE32(&out[start - 4], outLen - start);
		written++;
		pos += 8 + len;
	}
	if (written == 0)
		return 0;
	WriteBE16(&out[10], (unsigned int)written);
	if (broken)
		printf("Warning: song %d (0x%08lX) has a broken track; written up to the error.\n", songNum, OfsToPtr(midi));

	snprintf(fileName, sizeof(fileName), "%s/song%d.mid", outPath, songNum);
	if ((f = OpenOutFile(fileName)) == NULL)
	{
		printf("ERROR: Unable to write to file song%d.mid!\n", songNum);
		return -1;
	}
	if (fwrite(out, 1, outLen, f) != outLen)
	{
		fclose(f);
		printf("ERROR: Unable to write to file song%d.mid!\n", songNum);
		return -1;
	}
	fclose(f);
	return 1;
}

/*----------------------------------------------------------------------------------------------
  Samples and the SoundFont*/

/*Write a sample header's PCM as WAV (once per header); returns 1 if written*/
static int DumpSample(unsigned long hdr, const char* samplePath)
{
	unsigned long length = ReadLE32(&rom[hdr]), rate = ReadLE32(&rom[hdr + 4]);
	unsigned long ls = ReadLE32(&rom[hdr + 12]), le = ReadLE32(&rom[hdr + 16]);
	unsigned long pcm = PtrAt(hdr + 20), i;
	unsigned char* data;
	char fileName[1100];
	int ok, loop = ls != 0 || le != 0;

	data = (unsigned char*)malloc(length);
	if (data == NULL)
		return 0;
	for (i = 0; i < length; i++)
		data[i] = rom[pcm + i] ^ 0x80;
	snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(hdr));
	ok = WriteWAV8(fileName, data, length, rate, loop && le > 0, ls, le > 0 ? le - 1 : 0);
	free(data);
	return ok;
}

static int FindSmp(unsigned long key)
{
	int i;
	for (i = 0; i < numSmp; i++)
		if (smpKey[i] == key)
			return smpIndex[i];
	return -2;
}

static void KeepSmp(unsigned long key, int idx)
{
	if (numSmp < SMF_MAX_SAMPLES)
	{
		smpKey[numSmp] = key;
		smpIndex[numSmp] = idx;
		numSmp++;
	}
}

/*SoundFont sample of an 'A'/'F' instrument's header; *looped tells whether it loops*/
static int PcmSample(SF2File* sf, unsigned long hdr, int* looped)
{
	unsigned long length = ReadLE32(&rom[hdr]), rate = ReadLE32(&rom[hdr + 4]);
	unsigned long root = ReadLE32(&rom[hdr + 8]);
	unsigned long ls = ReadLE32(&rom[hdr + 12]), le = ReadLE32(&rom[hdr + 16]);
	unsigned long pcm = PtrAt(hdr + 20), i;
	int16_t* data;
	char name[32];
	int idx;

	*looped = ls != 0 || le != 0;
	if ((idx = FindSmp(hdr)) != -2)
		return idx;
	data = (int16_t*)malloc(length * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (i = 0; i < length; i++)
		data[i] = (int16_t)((signed char)rom[pcm + i] * 256);
	snprintf(name, sizeof(name), "Smp %08lX", OfsToPtr(hdr));
	if (*looped)
		idx = SF2AddSample(sf, name, data, length, rate, (int)root, 0, ls, le);
	else
		idx = SF2AddSample(sf, name, data, length, rate, (int)root, 0, 0, length);
	free(data);
	KeepSmp(hdr, idx);
	return idx;
}

/*SoundFont sample of a 'P'/'Q' instrument: one looped period of the square or wave, or noise*/
static int PsgSample(SF2File* sf, unsigned long ins)
{
	unsigned long psg = ReadLE32(&rom[ins + 0x20]);
	int ch = (int)(psg & 3), duty = (int)((psg >> 17) & 3), i, j, idx;
	unsigned long key;
	int16_t data[4096];
	char name[32];

	if (ch == 2)
	{
		unsigned long wave = PtrAt(ins + 4);
		key = 0x80000000UL | (wave + 0x100);
		if ((idx = FindSmp(key)) != -2)
			return idx;
		for (i = 0; i < 4; i++)
			for (j = 0; j < 32; j++)
			{
				int n = wave != 0 && wave + 16 <= romLen ? (j & 1 ? rom[wave + j / 2] & 15 : rom[wave + j / 2] >> 4) : 8;
				data[i * 32 + j] = (int16_t)((2 * n - 15) * SMF_PSG_AMP / 15);
			}
		snprintf(name, sizeof(name), "Wave %08lX", wave ? OfsToPtr(wave) : 0);
		/*The wave channel plays its 32 points at half the squares' rate: one octave lower*/
		idx = SF2AddSample(sf, name, data, 128, 32 * 440, 81, 0, 0, 128);
	}
	else if (ch == 3)
	{
		int shortLfsr = (psg >> 22) & 1;
		unsigned int lfsr = 0x7FFF;
		key = 0x40000000UL | (unsigned long)shortLfsr;
		if ((idx = FindSmp(key)) != -2)
			return idx;
		for (i = 0; i < 4096; i++)
		{
			int bit = (lfsr ^ (lfsr >> 1)) & 1;
			lfsr = (lfsr >> 1) | (bit << 14);
			if (shortLfsr)
				lfsr = (lfsr & ~0x40) | (bit << 6);
			data[i] = (int16_t)((lfsr & 1) ? -SMF_PSG_AMP : SMF_PSG_AMP);
		}
		snprintf(name, sizeof(name), "Noise %d", shortLfsr ? 7 : 15);
		idx = SF2AddSample(sf, name, data, 4096, 22050, 60, 0, 0, 4096);
	}
	else
	{
		static const int high[4] = { 4, 8, 16, 24 };
		key = 0x20000000UL | (unsigned long)duty;
		if ((idx = FindSmp(key)) != -2)
			return idx;
		for (i = 0; i < 128; i++)
			data[i] = (int16_t)((i % 32) < high[duty] ? SMF_PSG_AMP : -SMF_PSG_AMP);
		snprintf(name, sizeof(name), "Square %d", duty);
		idx = SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128);
	}
	KeepSmp(key, idx);
	return idx;
}

static int TimeCents(double sec)
{
	int tc;
	if (sec <= 0.001)
		return -12000;
	tc = (int)floor(1200.0 * log(sec) / log(2.0) + 0.5);
	return tc < -12000 ? -12000 : tc > 8000 ? 8000 : tc;
}

/*Frames for a linear envelope stage of `span` at `rate` per frame, in seconds*/
static double StageTime(unsigned long rate, unsigned long span)
{
	if (span == 0 || span > 0x80000000UL)
		return 0.0;
	if (rate == 0 || rate > 0x80000000UL)
		return 100.0;
	return ceil((double)span / rate) / SMF_FRAME_HZ;
}

/*One zone for instrument `ins` over keys lo-hi; drumKey >= 0: it plays at that key (drum map)*/
static void AddZone(SF2File* sf, unsigned long ins, int lo, int hi, int drumKey, int pan)
{
	int type = rom[ins], idx, looped = 1, sus;
	unsigned long envStart = ReadLE32(&rom[ins + 8]), sustain = ReadLE32(&rom[ins + 12]);
	unsigned long attack = ReadLE32(&rom[ins + 16]), decay = ReadLE32(&rom[ins + 20]);
	unsigned long susRate = ReadLE32(&rom[ins + 24]), release = ReadLE32(&rom[ins + 28]);
	double att, dec, rel, level;

	if (type == 'A' || type == 'F')
		idx = PcmSample(sf, PtrAt(ins + 4), &looped);
	else
		idx = PsgSample(sf, ins);
	if (idx < 0)
		return;

	if (sustain > SMF_FULL_ENV)
		sustain = SMF_FULL_ENV;
	/*The driver's envelope is linear in amplitude; a SoundFont's decay and release are linear in
	  decibels over 96 dB. Each stage is matched where it matters to the ear: the decay where it
	  reaches the sustain level, the release where it is 40 dB down (a linear fade is there
	  after 99% of its time). Times run from full level, as in both.*/
	att = envStart >= SMF_FULL_ENV ? 0.0 : StageTime(attack, SMF_FULL_ENV - envStart);
	level = sustain / (double)SMF_FULL_ENV;
	if (susRate != 0 && susRate < 0x80000000UL && sustain != 0)
	{
		/*decays on to silence while held: one stage from full to nothing*/
		dec = (StageTime(decay, SMF_FULL_ENV - sustain) + StageTime(susRate, sustain)) * 96.0 / 40.0;
		sus = 1440;
	}
	else if (level >= 0.999)
	{
		dec = 0.0;
		sus = 0;
	}
	else
	{
		double target = level > 0.01 ? -20.0 * log10(level) : 40.0;
		dec = StageTime(decay, SMF_FULL_ENV) * (1.0 - (level > 0.01 ? level : 0.01)) * 96.0 / target;
		sus = level > 0.0 ? (int)floor(target * 10.0 + 0.5) : 1440;
	}
	rel = StageTime(release, SMF_FULL_ENV) * 0.99 * 96.0 / 40.0;

	SF2NewInstZone(sf);
	SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);
	if (pan != 0)
		SF2InstGen(sf, SF2_GEN_PAN, pan * 500 / 64 < -500 ? -500 : pan * 500 / 64 > 500 ? 500 : pan * 500 / 64);
	SF2InstGen(sf, SF2_GEN_ATTACK_VOL, TimeCents(att));
	SF2InstGen(sf, SF2_GEN_DECAY_VOL, TimeCents(dec));
	SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, sus);
	SF2InstGen(sf, SF2_GEN_RELEASE_VOL, TimeCents(rel));
	if (type == 'F')
		SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 0);		/*always the sample's own pitch*/
	else if (drumKey >= 0 && drumKey != lo)
		SF2InstGen(sf, SF2_GEN_COARSE_TUNE, drumKey - lo);
	SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, looped ? 1 : 0);
	SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
}

static int PlainType(int t)
{
	return t == 'A' || t == 'F' || t == 'P' || t == 'Q';
}

/*Preset for bank b, program p; returns 1 if added*/
static int AddPreset(SF2File* sf, int b, int p)
{
	unsigned long ins = PtrAt(bankOfs[b] + p * 4);
	int type = InstType(ins), inst, k;
	char name[32];

	if (type == 0)
		return 0;
	snprintf(name, sizeof(name), "%c %08lX", type, OfsToPtr(ins));
	inst = SF2NewInstrument(sf, name);
	if (inst < 0)
		return 0;

	if (PlainType(type))
		AddZone(sf, ins, 0, 127, -1, 0);
	else if (type == 'R')
	{
		/*key k plays table[k - base] at that instrument's own key and pan; keys outside the kit
		  read the neighbouring data, as on the GBA. Only the keys the songs play get a zone
		  (a drum map has no length, and all keys of all kits would overflow the SoundFont).*/
		long base = (long)(ReadLE32(&rom[ins]) >> 8);
		unsigned long table = PtrAt(ins + 4);
		for (k = 0; k < 128 && table != 0; k++)
		{
			long e = (long)table + (k - base) * 4;
			unsigned long sub;
			int pan;
			if (!(keyUsed[b][p][k >> 3] & (1 << (k & 7))) || e < 0 || (unsigned long)e + 4 > romLen)
				continue;
			sub = PtrAt((unsigned long)e);
			if (!PlainType(InstType(sub)))
				continue;
			pan = (short)ReadLE16(&rom[sub + 2]);
			AddZone(sf, sub, k, k, rom[sub + 1] & 0x7F, pan == 127 ? 0 : pan);
		}
	}
	else
	{
		/*'S': key k plays table[keymap[k - base]] at key k; runs of the same instrument share a zone*/
		long base = (long)(ReadLE32(&rom[ins]) >> 8);
		unsigned long keymap = PtrAt(ins + 4), table = PtrAt(ins + 8), prev = 0;
		int start = 0;
		for (k = 0; k <= 128 && keymap != 0 && table != 0; k++)
		{
			unsigned long sub = 0;
			if (k < 128)
			{
				long m = (long)keymap + (k - base);
				if (m >= 0 && (unsigned long)m < romLen && table + rom[m] * 4 + 4 <= romLen)
				{
					sub = PtrAt(table + rom[m] * 4);
					if (!PlainType(InstType(sub)))
						sub = 0;
				}
			}
			if (sub != prev || k == 128)
			{
				if (prev != 0)
					AddZone(sf, prev, start, k - 1, -1, 0);
				prev = sub;
				start = k;
			}
		}
	}
	if (SF2InstZoneCount(sf, inst) == 0)
	{
		SF2DropInstrument(sf);
		return 0;
	}
	SF2AddPreset(sf, name, p, b, inst);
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
	for (b = 0; b < numBanks; b++)
	{
		if (!bankUsed[b] || bankOfs[b] == 0)
			continue;
		for (p = 0; p < bankLen[b] && p < 128; p++)
			*numPresets += AddPreset(sf, b, p);
	}
	ok = SF2Write(sf, sf2Path);
	SF2Free(sf);
	if (ok)
		printf("SoundFont: %d preset(s) written to %s\n", *numPresets, sf2Path);
	return ok;
}

int SMFProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	unsigned long tableOfs, banksOfs, s;
	char samplePath[1100];
	unsigned long* dumped;
	int numDumped = 0, b, p, songs = 0, err = 0, presets = 0;

	rom = ctx->romData;
	romLen = ctx->romSize;
	tableOfs = ROMPtrToOfs(program->table);
	banksOfs = ROMPtrToOfs(program->banks);
	numBanks = (int)program->numBanks;
	if (numBanks > SMF_MAX_BANKS)
		numBanks = SMF_MAX_BANKS;
	if (tableOfs + program->entries * 20 > romLen || banksOfs + numBanks * 4 > romLen)
	{
		printf("ERROR: SMF tables are outside the ROM!\n");
		return -1;
	}

	/*Banks: each runs to the next bank's array or the bank table, at most 128 programs*/
	for (b = 0; b < numBanks; b++)
		bankOfs[b] = PtrAt(banksOfs + b * 4);
	for (b = 0; b < numBanks; b++)
	{
		unsigned long next = banksOfs > bankOfs[b] ? banksOfs : bankOfs[b] + 512;
		int b2;
		if (bankOfs[b] == 0)
		{
			bankLen[b] = 0;
			continue;
		}
		for (b2 = 0; b2 < numBanks; b2++)
			if (bankOfs[b2] > bankOfs[b] && bankOfs[b2] < next)
				next = bankOfs[b2];
		bankLen[b] = (int)((next - bankOfs[b]) / 4);
		if (bankLen[b] > 128)
			bankLen[b] = 128;
	}
	memset(bankUsed, 0, sizeof(bankUsed));
	memset(keyUsed, 0, sizeof(keyUsed));

	/*Songs*/
	out = NULL;
	outLen = outCap = 0;
	for (s = 0; s < program->entries; s++)
	{
		int r = ConvertSong(tableOfs + s * 20, (int)s + 1, ctx->outPath);
		if (r > 0)
			songs++;
		else if (r < 0)
		{
			err = 1;
			break;
		}
	}
	free(out);
	out = NULL;

	/*Samples of the banks the songs use, as WAV*/
	snprintf(samplePath, sizeof(samplePath), "%s/samples", ctx->outPath);
	_mkdir(samplePath);
	dumped = (unsigned long*)malloc(SMF_MAX_SAMPLES * sizeof(unsigned long));
	if (dumped == NULL)
		return -1;
	for (b = 0; b < numBanks; b++)
	{
		if (!bankUsed[b] || bankOfs[b] == 0)
			continue;
		for (p = 0; p < bankLen[b]; p++)
		{
			unsigned long ins = PtrAt(bankOfs[b] + p * 4);
			unsigned long subs[2 * 128];
			int numSubs = 0, k, t = InstType(ins);
			if (t == 'A' || t == 'F')
				subs[numSubs++] = ins;
			else if (t == 'R' || t == 'S')
			{
				/*the instruments a drum map or key split can reach*/
				unsigned long table = PtrAt(ins + (t == 'R' ? 4 : 8));
				for (k = 0; k < 128 && table != 0 && table + k * 4 + 4 <= romLen; k++)
				{
					unsigned long sub = PtrAt(table + k * 4);
					int st = InstType(sub);
					if (st == 'A' || st == 'F')
						subs[numSubs++] = sub;
				}
			}
			for (k = 0; k < numSubs; k++)
			{
				unsigned long hdr = PtrAt(subs[k] + 4);
				int d, seen = 0;
				for (d = 0; d < numDumped && !seen; d++)
					seen = dumped[d] == hdr;
				if (seen || numDumped >= SMF_MAX_SAMPLES)
					continue;
				dumped[numDumped++] = hdr;
				DumpSample(hdr, samplePath);
			}
		}
	}
	free(dumped);

	printf("SMF: %d song(s), %d sample(s)\n", songs, numDumped);
	if (!WriteSoundFont(ctx->outPath, &presets))
		err = 1;
	return err ? -1 : (songs > 0);
}
