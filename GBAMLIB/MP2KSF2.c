/*AGB MediaPlayer 2000 (M4A): voicegroups to SoundFont 2 (.sf2)
  One bank per voicegroup, one preset per voice (program = voice number).
  DirectSound voices use the ROM samples; the Game Boy (CGB) voices are synthesised:
  square waves (4 duty cycles), the wave channel (16-byte wave data) and noise (LFSR).
  Ideas from GBA Mus Riper by Bregalad; the envelope times are derived from how m4a steps them.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "Shared.h"
#include "SF2.h"
#include "MP2KSF2.h"

#define FRAME_RATE		59.7275		/*GBA frame rate: m4a steps envelopes once per frame*/
#define PSG_AMP			0x3D00		/*amplitude of the synthesised CGB waves: m4a plays one DirectSound voice at most at half the DMA range (+-63 of 128, x4 at 100%: +-252) and a PSG channel at envelope 15 with NR50 = 0x77 and PSG mix 100% at +-120, so a full-volume CGB wave is 120/252 of a full-scale sample*/
#define PSG_RATE		44100
#define NOISE_RATE		32768		/*one LFSR step per sample point*/
#define MAX_CACHE		4096

static unsigned char* rom;
static unsigned long romLen;
static SF2File* sf;

/*Sample and instrument caches (ROM offset -> SF2 index)*/
static unsigned long dsOfs[MAX_CACHE]; static int dsIdx[MAX_CACHE]; static int dsLoop[MAX_CACHE]; static int numDs;
static unsigned long waveOfs[MAX_CACHE]; static int waveIdx[MAX_CACHE]; static int numWave;
static unsigned long instOfs[MAX_CACHE]; static int instIdx[MAX_CACHE]; static int numInstC;
static int pulseIdx[4][3];			/*duty x segment*/
static int noiseIdx[2];				/*normal, metallic*/
static int pulseRoot[3];			/*root key of each square segment sample*/
static int waveRoot;				/*root key of the wave channel samples*/

/*Square segments: keys up to segMax use a period of segPeriod points at 44100 Hz*/
static const int segMax[3] = { 52, 76, 127 };
static const int segPeriod[3] = { 256, 64, 16 };

/*m4a gNoiseTable: NR43 value for key 21-80*/
static const unsigned char noiseTable[60] =
{
	0xD7, 0xD6, 0xD5, 0xD4, 0xC7, 0xC6, 0xC5, 0xC4, 0xB7, 0xB6, 0xB5, 0xB4, 0xA7, 0xA6, 0xA5, 0xA4,
	0x97, 0x96, 0x95, 0x94, 0x87, 0x86, 0x85, 0x84, 0x77, 0x76, 0x75, 0x74, 0x67, 0x66, 0x65, 0x64,
	0x57, 0x56, 0x55, 0x54, 0x47, 0x46, 0x45, 0x44, 0x37, 0x36, 0x35, 0x34, 0x27, 0x26, 0x25, 0x24,
	0x17, 0x16, 0x15, 0x14, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00
};

static int GetSynthSample(unsigned long ofs, unsigned long pitch);

static int FindCache(const unsigned long* list, int count, unsigned long ofs)
{
	int i;
	for (i = 0; i < count; i++)
		if (list[i] == ofs)
			return i;
	return -1;
}

/*Seconds to SF2 timecents*/
static int TimeCents(double seconds)
{
	double tc;
	if (seconds <= 0.001)
		return -12000;
	tc = 1200.0 * log(seconds) / log(2.0);
	if (tc < -12000) tc = -12000;
	if (tc > 8000) tc = 8000;
	return (int)floor(tc + 0.5);
}

/*Pitch of a sample as a MIDI key (fractional) to root key + correction in cents*/
static void KeyToRoot(double key, int* root, int* correction)
{
	*root = (int)floor(key + 0.5);
	*correction = (int)floor((*root - key) * 100.0 + 0.5);
}

/* ------------------------------------------------------------------------- */
/* Samples                                                                   */
/* ------------------------------------------------------------------------- */

/*Golden Sun (Camelot) synth sample: after the 16-byte header, 0x80, the type (0 pulse,
  1 saw, anything else triangle) and for the pulse: duty base, duty step, depth, initial duty.
  One period of the wave is 64 points at the header's rate (rate/64 = C4 at key 60).
  The pulse's duty moves once per frame (a triangle LFO, as in ipatix's agbplay): the sample
  holds one whole LFO cycle with a frame rounded to 4 periods (256 points), so it loops cleanly.*/
static int GetSynthSample(unsigned long ofs, unsigned long pitch)
{
	const unsigned char* p = &rom[ofs + 16];
	int synthType = p[1] == 0 ? 0 : p[1] == 1 ? 1 : 2;
	double rate = pitch / 1024.0;
	unsigned long rateInt = (unsigned long)floor(rate + 0.5);
	int correction = (int)floor(1200.0 * log(rate / rateInt) / log(2.0) + 0.5);
	int16_t* pcm;
	unsigned long count, i;
	int idx;
	char name[32];

	if (synthType == 0)
	{
		unsigned int step = p[3], frames = 1, f;
		uint32_t lfo = 0;

		/*Frames until the LFO position (+step<<24 per frame) comes back to its start*/
		if (step != 0)
		{
			unsigned int g = 256, b = step;
			while (b != 0) { unsigned int t = g % b; g = b; b = t; }
			frames = 256 / g;
		}
		count = frames * 256;
		pcm = (int16_t*)malloc(count * sizeof(int16_t));
		if (pcm == NULL)
			return -1;
		for (f = 0; f < frames; f++)
		{
			uint32_t th = ((uint32_t)p[5] << 24) + lfo;
			double duty;
			th = (int32_t)th < 0 ? ~th >> 8 : th >> 8;
			th = th * p[4] + ((uint32_t)p[2] << 24);
			duty = th / 4294967296.0;
			for (i = 0; i < 256; i++)
			{
				double x = (i % 64) / 64.0;
				double v = (x < duty ? 0.5 : -0.5) + 0.5 - duty;	/*no DC offset*/
				pcm[f * 256 + i] = (int16_t)floor(v * 2.0 * 0x3000 + 0.5);
			}
			lfo += (uint32_t)step << 24;
		}
	}
	else if (synthType == 1)
	{
		/*Saw: Camelot's mixer code (via agbplay), run until it settles, then one period kept*/
		uint32_t pos = 0;
		double peak = 1.0;
		int16_t tmp[64];
		count = 64;
		pcm = (int16_t*)malloc(count * sizeof(int16_t));
		if (pcm == NULL)
			return -1;
		for (i = 0; i < 64 * 64; i++)
		{
			double x = (i % 64) / 64.0;
			uint32_t v1 = (uint32_t)(x * 256.0) - 0x70;
			uint32_t v2 = (uint32_t)(x * 65536.0) << 17;
			uint32_t v3 = v1 - (v2 >> 27);
			pos = v3 + (uint32_t)((int32_t)pos >> 1);
			if (i >= 63 * 64)
				tmp[i % 64] = (int16_t)(int32_t)pos;
		}
		for (i = 0; i < 64; i++)
			if (abs(tmp[i]) > peak)
				peak = abs(tmp[i]);
		for (i = 0; i < 64; i++)
			pcm[i] = (int16_t)floor(tmp[i] * 0x3000 / peak + 0.5);
	}
	else
	{
		count = 64;
		pcm = (int16_t*)malloc(count * sizeof(int16_t));
		if (pcm == NULL)
			return -1;
		for (i = 0; i < 64; i++)
		{
			double x = i / 64.0;
			double v = x < 0.5 ? 4.0 * x - 1.0 : 3.0 - 4.0 * x;
			pcm[i] = (int16_t)floor(v * 0x3000 + 0.5);
		}
	}

	/*A 64-point loop is too short for some SoundFont players: repeat the period to 2048 points*/
	if (count == 64)
	{
		int16_t* longer = (int16_t*)malloc(2048 * sizeof(int16_t));
		if (longer == NULL)
		{
			free(pcm);
			return -1;
		}
		for (i = 0; i < 2048; i++)
			longer[i] = pcm[i % 64];
		free(pcm);
		pcm = longer;
		count = 2048;
	}
	snprintf(name, sizeof(name), "%s %08lX", synthType == 0 ? "GSPulse" : synthType == 1 ? "GSSaw" : "GSTri", OfsToPtr(ofs));
	idx = SF2AddSample(sf, name, pcm, count, rateInt, 60, correction, 0, count);
	free(pcm);
	return idx;
}

static int neoRules;
static int dsReverse;	/*set while a reversed voice (type 0x10, or 0x20 in neo) asks for its sample*/

void MP2KSF2SetNeo(int neo)
{
	neoRules = neo;
}

/*Camelot ADPCM (Mario Tennis: Power Tour / Mario Power Tennis): the length is negative and
  its absolute value counts 4-bit codes, high nibble first, with no blocks or table. Each code
  adds (code << 28) >> (shift / 2) to a 16-bit level, then shift += 4 - |code|; the level is in
  8-bit sample units. Decoder as in ipatix's agbplay (taken from the game's ARM code).
  Game Freak DPCM (WaveData type 1): blocks of 33 bytes = 64 samples, a start byte and then
  deltas from a 16-entry table, high nibble first.*/
long MP2KDecodeCompressed(const unsigned char* romData, unsigned long romSize, unsigned long ofs, short** out)
{
	static const signed char gfDelta[16] = { 0, 1, 4, 9, 16, 25, 36, 49, -64, -49, -36, -25, -16, -9, -4, -1 };
	unsigned int type;
	unsigned long length, i;
	short* pcm;

	*out = NULL;
	if (ofs + 16 > romSize)
		return -1;
	type = ReadLE16(&romData[ofs]);
	length = ReadLE32(&romData[ofs + 12]);

	if (type == 0 && length >= 0x80000000UL)
	{
		int level = 0;
		unsigned int shift = 0x38;
		length = (unsigned long)(-(long)length);
		if (length == 0 || (length + 1) / 2 > romSize - ofs - 16)
			return -1;
		pcm = (short*)malloc(length * sizeof(short));
		if (pcm == NULL)
			return -1;
		for (i = 0; i < length; i++)
		{
			unsigned char b = romData[ofs + 16 + (i >> 1)];
			uint32_t code = (uint32_t)((i & 1) ? (b & 0x0F) : (b >> 4)) << 28;
			long v;
			if (shift <= 63)
				level = (int16_t)(level + ((int32_t)code >> (shift >> 1)));
			if (code & 0x80000000UL)
				code = (uint32_t)(-(int32_t)code);
			shift = (shift + 4 - (code >> 28)) & 0xFF;
			/*Levels reach about twice the 8-bit range: scale by 135 (not 256) so they fit*/
			v = (long)level * 135;
			pcm[i] = (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
		}
		*out = pcm;
		return (long)length;
	}
	if (type == 1 && !neoRules)
	{
		unsigned long blocks = (length + 63) / 64;
		if (length == 0 || blocks * 33 > romSize - ofs - 16)
			return -1;
		pcm = (short*)malloc(blocks * 64 * sizeof(short));
		if (pcm == NULL)
			return -1;
		for (i = 0; i < blocks; i++)
		{
			const unsigned char* blk = &romData[ofs + 16 + i * 33];
			signed char acc = (signed char)blk[0];
			int j;
			pcm[i * 64] = (short)(acc * 256);
			acc = (signed char)(acc + gfDelta[blk[1] & 0x0F]);
			pcm[i * 64 + 1] = (short)(acc * 256);
			for (j = 2; j < 64; j += 2)
			{
				acc = (signed char)(acc + gfDelta[blk[1 + j / 2] >> 4]);
				pcm[i * 64 + j] = (short)(acc * 256);
				acc = (signed char)(acc + gfDelta[blk[1 + j / 2] & 0x0F]);
				pcm[i * 64 + j + 1] = (short)(acc * 256);
			}
		}
		*out = pcm;
		return (long)length;
	}
	return 0;
}

/*DirectSound sample: header {u16 type, u16 flags (0x4000 = loop), u32 pitch (rate*1024), u32 loop start, u32 length}*/
static int GetDSSample(unsigned long ofs, int* looped)
{
	unsigned long key = dsReverse ? (ofs | 0x40000000UL) : ofs;	/*reversed copies are separate samples*/
	int c = FindCache(dsOfs, numDs, key);
	unsigned int type, flags;
	unsigned long pitch, loopStart, length, i;
	double rate;
	unsigned long rateInt;
	int correction, idx;
	int16_t* pcm;
	char name[32];

	if (c >= 0)
	{
		*looped = dsLoop[c];
		return dsIdx[c];
	}
	if (numDs >= MAX_CACHE || ofs + 16 > romLen)
		return -1;

	type = ReadLE16(&rom[ofs]);
	flags = ReadLE16(&rom[ofs + 2]);
	pitch = ReadLE32(&rom[ofs + 4]);
	loopStart = ReadLE32(&rom[ofs + 8]);
	length = ReadLE32(&rom[ofs + 12]);
	{
		short* dec;
		long n = MP2KDecodeCompressed(rom, romLen, ofs, &dec);
		if (n > 0)
		{
			rate = pitch / 1024.0;
			if (rate < 500 || rate > 200000)
			{
				free(dec);
				return -1;
			}
			rateInt = (unsigned long)floor(rate + 0.5);
			correction = (int)floor(1200.0 * log(rate / rateInt) / log(2.0) + 0.5);
			/*Camelot samples never loop; Game Freak ones use the normal loop flag*/
			*looped = type == 1 && flags == 0x4000 && loopStart < (unsigned long)n;
			if (dsReverse)
			{
				long k;
				for (k = 0; k < n / 2; k++) { short t = dec[k]; dec[k] = dec[n - 1 - k]; dec[n - 1 - k] = t; }
				*looped = 0;
			}
			snprintf(name, sizeof(name), "%s %08lX", type == 1 ? "DPCM" : "ADPCM", OfsToPtr(ofs));
			idx = SF2AddSample(sf, name, dec, (unsigned long)n, rateInt, 60, correction, *looped ? loopStart : 0, (unsigned long)n);
			free(dec);
			dsOfs[numDs] = key; dsIdx[numDs] = idx; dsLoop[numDs] = *looped; numDs++;
			return idx;
		}
	}
	if (neoRules && type == 0 && flags != 0)
		flags = 0x4000;		/*neo: any non-zero flags word loops*/
	if (type != 0 || (flags != 0 && flags != 0x4000))	/*compressed or not a sample*/
		return -1;
	/*Golden Sun (Camelot) synth: length and loop start 0, data 0x80 then the wave type*/
	if (length == 0 && loopStart == 0 && ofs + 24 <= romLen && rom[ofs + 16] == 0x80 &&
		pitch >= 1024 * 500 && pitch <= 1024UL * 200000)
	{
		idx = GetSynthSample(ofs, pitch);
		*looped = 1;
		dsOfs[numDs] = key; dsIdx[numDs] = idx; dsLoop[numDs] = 1; numDs++;
		return idx;
	}
	if (length == 0 || length > romLen - ofs - 16 || pitch < 1024 * 500 || pitch > 1024UL * 200000)
		return -1;

	rate = pitch / 1024.0;
	rateInt = (unsigned long)floor(rate + 0.5);
	correction = (int)floor(1200.0 * log(rate / rateInt) / log(2.0) + 0.5);

	pcm = (int16_t*)malloc(length * sizeof(int16_t));
	if (pcm == NULL)
		return -1;
	for (i = 0; i < length; i++)
		pcm[i] = (int16_t)((signed char)rom[ofs + 16 + (dsReverse ? length - 1 - i : i)] * 256);

	*looped = !dsReverse && flags == 0x4000 && loopStart < length;
	snprintf(name, sizeof(name), "%s %08lX", dsReverse ? "Rev" : "Smp", OfsToPtr(ofs));
	idx = SF2AddSample(sf, name, pcm, length, rateInt, 60, correction,
		*looped ? loopStart : 0, length);
	free(pcm);

	dsOfs[numDs] = key; dsIdx[numDs] = idx; dsLoop[numDs] = *looped; numDs++;
	return idx;
}

/*Square wave sample for one duty cycle and one key segment*/
static int GetPulseSample(int duty, int seg)
{
	static const int dutyEighths[4] = { 1, 2, 4, 6 };	/*12.5, 25, 50, 75 %*/
	static const char* dutyNames[4] = { "12", "25", "50", "75" };
	int16_t pcm[2048];
	int period = segPeriod[seg];
	int count = 2048 / period * period;
	int high = period * dutyEighths[duty] / 8;
	int i, root, correction;
	double key;
	char name[32];

	if (pulseIdx[duty][seg] >= 0)
		return pulseIdx[duty][seg];
	for (i = 0; i < count; i++)
		pcm[i] = (int16_t)((i % period) < high ? PSG_AMP : -PSG_AMP);
	key = 69.0 + 12.0 * log((double)PSG_RATE / period / 440.0) / log(2.0);
	KeyToRoot(key, &root, &correction);
	pulseRoot[seg] = root;
	snprintf(name, sizeof(name), "Square %s%% %c", dutyNames[duty], 'A' + seg);
	pulseIdx[duty][seg] = SF2AddSample(sf, name, pcm, count, PSG_RATE, root, correction, 0, count);
	return pulseIdx[duty][seg];
}

/*Wave channel sample: 16 bytes = 32 4-bit points (high nibble first). m4a sets the wave
  channel's frequency register like the squares', and the hardware plays the 32 points at half
  that rate, so a wave voice sounds an octave below the note (as GBA Mus Riper also does).*/
static int GetWaveSample(unsigned long ofs)
{
	int16_t pcm[2048];
	int c = FindCache(waveOfs, numWave, ofs);
	int i, j, n, sum, root, correction, idx;
	double key;
	char name[32];

	if (c >= 0)
		return waveIdx[c];
	if (numWave >= MAX_CACHE || ofs + 16 > romLen)
		return -1;
	/*The DAC output has a DC offset; centre the wave on its mean so it does not click*/
	for (i = 0, sum = 0; i < 32; i++)
		sum += (i & 1) ? (rom[ofs + i / 2] & 0x0F) : (rom[ofs + i / 2] >> 4);
	for (i = 0; i < 32; i++)
	{
		n = rom[ofs + i / 2];
		n = (i & 1) ? (n & 0x0F) : (n >> 4);
		for (j = 0; j < 8; j++)
			pcm[i * 8 + j] = (int16_t)((n * 32 - sum) * PSG_AMP / (15 * 16));
	}
	for (i = 256; i < 2048; i++)
		pcm[i] = pcm[i - 256];
	/*256 points per buffer at 44100 Hz = 172.3 Hz, played for a note of twice that*/
	key = 69.0 + 12.0 * log(2.0 * PSG_RATE / 256.0 / 440.0) / log(2.0);
	KeyToRoot(key, &root, &correction);
	waveRoot = root;
	snprintf(name, sizeof(name), "Wave %08lX", OfsToPtr(ofs));
	idx = SF2AddSample(sf, name, pcm, 2048, PSG_RATE, root, correction, 0, 2048);
	waveOfs[numWave] = ofs; waveIdx[numWave] = idx; numWave++;
	return idx;
}

/*Noise sample: the LFSR output, one step per point (15-bit or 7-bit "metallic")*/
static int GetNoiseSample(int metallic)
{
	int16_t* pcm;
	unsigned int lfsr = 0x7FFF, bit;
	int count = metallic ? 127 * 16 : 32767;
	int i;

	if (noiseIdx[metallic] >= 0)
		return noiseIdx[metallic];
	pcm = (int16_t*)malloc(count * sizeof(int16_t));
	if (pcm == NULL)
		return -1;
	for (i = 0; i < count; i++)
	{
		pcm[i] = (int16_t)((lfsr & 1) ? -PSG_AMP : PSG_AMP);
		bit = (lfsr ^ (lfsr >> 1)) & 1;
		lfsr = (lfsr >> 1) | (bit << 14);
		if (metallic)
			lfsr = (lfsr & ~0x40u) | (bit << 6);
	}
	noiseIdx[metallic] = SF2AddSample(sf, metallic ? "Noise 7-bit" : "Noise 15-bit", pcm, count, NOISE_RATE, 60, 0, 0, count);
	free(pcm);
	return noiseIdx[metallic];
}

/*Tuning (cents from the noise sample's own rate) of the noise for a key, as m4a sets NR43*/
static int NoiseCents(int key)
{
	int idx = key <= 20 ? 0 : (key - 21 > 59 ? 59 : key - 21);
	int s = noiseTable[idx] >> 4;
	int r = noiseTable[idx] & 7;
	double clock = 524288.0 / (r == 0 ? 0.5 : r) / pow(2.0, s + 1);
	double cents = 1200.0 * log(clock / NOISE_RATE) / log(2.0);
	if (cents < -12000) cents = -12000;
	if (cents > 12000) cents = 12000;
	return (int)floor(cents + 0.5);
}

/* ------------------------------------------------------------------------- */
/* Zones                                                                     */
/* ------------------------------------------------------------------------- */

static void Tune(int cents)
{
	int coarse = cents / 100;
	int fine = cents - coarse * 100;
	if (coarse != 0)
		SF2InstGen(sf, SF2_GEN_COARSE_TUNE, coarse);
	if (fine != 0)
		SF2InstGen(sf, SF2_GEN_FINE_TUNE, fine);
}

/*DirectSound envelope: attack adds A per frame up to 255, decay and release multiply by
  D/256 and R/256 per frame, sustain level S/255*/
static void DSEnvelope(const unsigned char* adsr)
{
	int a = adsr[0], d = adsr[1], s = adsr[2], r = adsr[3];

	if (a != 255)
		SF2InstGen(sf, SF2_GEN_ATTACK_VOL, TimeCents(a == 0 ? 10.0 : 255.0 / a / FRAME_RATE));
	if (s != 255)
	{
		/*Time to fall 100 dB at the decay rate*/
		SF2InstGen(sf, SF2_GEN_DECAY_VOL, d == 0 ? -12000 : TimeCents(100.0 / (20.0 * log10(256.0 / d)) / FRAME_RATE));
		SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, s == 0 ? 1440 : (int)floor(200.0 * log10(255.0 / s) + 0.5));
	}
	SF2InstGen(sf, SF2_GEN_RELEASE_VOL, r == 0 ? -12000 : TimeCents(100.0 / (20.0 * log10(256.0 / r)) / FRAME_RATE));
}

/*CGB envelope: 4-bit values; one step of the 0-15 volume every A, D or R frames*/
static void PSGEnvelope(const unsigned char* adsr)
{
	int a = adsr[0], d = adsr[1], s = adsr[2], r = adsr[3];

	if (a > 15 || d > 15 || s > 15 || r > 15)
		return;
	if (a != 0)
		SF2InstGen(sf, SF2_GEN_ATTACK_VOL, TimeCents(15.0 * a / FRAME_RATE));
	if (s != 15)
	{
		SF2InstGen(sf, SF2_GEN_DECAY_VOL, d == 0 ? -12000 : TimeCents(15.0 * d / FRAME_RATE));
		SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, s == 0 ? 1440 : (int)floor(200.0 * log10(15.0 / s) + 0.5));
	}
	SF2InstGen(sf, SF2_GEN_RELEASE_VOL, r == 0 ? -12000 : TimeCents(15.0 * r / FRAME_RATE));
}

static void Pan(int panByte)
{
	if (panByte & 0x80)
		SF2InstGen(sf, SF2_GEN_PAN, (panByte - 0xC0) * 500 / 64);
}

/*Add the zones of one simple voice (DirectSound or CGB) for keys lo-hi.
  drumKey >= 0: drum-kit key (lo = hi = drumKey), which plays the voice at its own key byte.*/
static int AddVoiceZones(unsigned long voiceOfs, int lo, int hi, int drumKey)
{
	const unsigned char* v = &rom[voiceOfs];
	int type = v[0];
	int baseKey = v[1];
	unsigned long dataOfs;
	int idx, looped, seg, k, zones = 0;

	switch (type & 0x07)
	{
	case 0:		/*DirectSound*/
		if (!ReadROMPtr((unsigned char*)&v[4], romLen, &dataOfs))
			return 0;
		/*Reversed playback: type bit 0x10 in the stock m4a driver (Pokemon's reversed cries),
		  bit 0x20 in the "neo" driver (where 0x10 plays forward)*/
		dsReverse = neoRules ? (type & 0x20) != 0 : (type & 0x10) != 0;
		idx = GetDSSample(dataOfs, &looped);
		dsReverse = 0;
		if (idx < 0)
			return 0;
		SF2NewInstZone(sf);
		SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);
		Pan(v[3]);
		DSEnvelope(&v[8]);
		if (type & 0x08)
			SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 0);		/*fixed frequency*/
		else if (drumKey >= 0)
			SF2InstGen(sf, SF2_GEN_ROOT_KEY, 60 + drumKey - baseKey);
		SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, looped ? 1 : 0);
		SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
		return 1;

	case 1:		/*Square 1 (byte 3 is the sweep)*/
	case 2:		/*Square 2*/
		if (ReadLE32((unsigned char*)&v[4]) > 3)
			return 0;
		for (seg = 0; seg < 3; seg++)
		{
			int segLo = seg == 0 ? 0 : segMax[seg - 1] + 1;
			int zLo = lo > segLo ? lo : segLo;
			int zHi = hi < segMax[seg] ? hi : segMax[seg];
			int playKey = drumKey >= 0 ? baseKey : -1;

			if (drumKey >= 0)
			{
				/*One zone: the segment that holds the key byte*/
				if (baseKey < segLo || baseKey > segMax[seg])
					continue;
				zLo = zHi = drumKey;
			}
			else if (zLo > zHi)
				continue;
			idx = GetPulseSample(v[4] & 3, seg);
			if (idx < 0)
				continue;
			SF2NewInstZone(sf);
			SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, zLo, zHi);
			if ((type & 0x07) == 2)
				Pan(v[3]);
			PSGEnvelope(&v[8]);
			if (playKey >= 0)
			{
				SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 0);
				Tune((playKey - pulseRoot[seg]) * 100);	/*fixed pitch: the voice's own key*/
			}
			SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, 1);
			SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
			zones++;
		}
		return zones;

	case 3:		/*Wave channel*/
		if (!ReadROMPtr((unsigned char*)&v[4], romLen, &dataOfs))
			return 0;
		idx = GetWaveSample(dataOfs);
		if (idx < 0)
			return 0;
		SF2NewInstZone(sf);
		SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);
		Pan(v[3]);
		PSGEnvelope(&v[8]);
		if (drumKey >= 0)
		{
			SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 0);
			Tune((baseKey - waveRoot) * 100);
		}
		SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, 1);
		SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
		return 1;

	case 4:		/*Noise: the key picks the LFSR clock (m4a gNoiseTable), not a pitch*/
		if (ReadLE32((unsigned char*)&v[4]) > 1)
			return 0;
		idx = GetNoiseSample(v[4] & 1);
		if (idx < 0)
			return 0;
		for (k = lo; k <= hi; k++)
		{
			int zHi = k;
			int noteKey = drumKey >= 0 ? baseKey : k;

			/*Keys up to 21 and from 80 sound the same: one zone each*/
			if (drumKey < 0 && k <= 21)
				zHi = hi < 21 ? hi : 21;
			else if (drumKey < 0 && k >= 80)
				zHi = hi;
			SF2NewInstZone(sf);
			SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, k, zHi);
			Pan(v[3]);
			PSGEnvelope(&v[8]);
			SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 0);
			Tune(NoiseCents(noteKey));
			SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, 1);
			SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
			zones++;
			k = zHi;
		}
		return zones;

	default:
		return 0;
	}
}

/*Build (or reuse) the SF2 instrument for one voicegroup entry; -1 if it has no sound*/
static int GetInstrument(unsigned long voiceOfs)
{
	const unsigned char* v;
	unsigned long subOfs, mapOfs;
	char name[32];
	int c, inst, k, zones = 0;

	if (voiceOfs + 12 > romLen)
		return -1;
	/*Voicegroups often repeat the same voice: reuse an instrument with the same 12 bytes*/
	for (c = 0; c < numInstC; c++)
		if (memcmp(&rom[instOfs[c]], &rom[voiceOfs], 12) == 0)
			return instIdx[c];
	if (numInstC >= MAX_CACHE)
		return -1;
	v = &rom[voiceOfs];

	switch (v[0])
	{
	case 0x00: case 0x08: case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: case 0x38:
		snprintf(name, sizeof(name), "DS %08lX", OfsToPtr(voiceOfs));
		break;
	case 0x01: case 0x02: case 0x09: case 0x0A:
		snprintf(name, sizeof(name), "Square %08lX", OfsToPtr(voiceOfs));
		break;
	case 0x03: case 0x0B:
		snprintf(name, sizeof(name), "Wave %08lX", OfsToPtr(voiceOfs));
		break;
	case 0x04: case 0x0C:
		snprintf(name, sizeof(name), "Noise %08lX", OfsToPtr(voiceOfs));
		break;
	case 0x40:
		snprintf(name, sizeof(name), "Split %08lX", OfsToPtr(voiceOfs));
		break;
	case 0x80:
		snprintf(name, sizeof(name), "Drums %08lX", OfsToPtr(voiceOfs));
		break;
	default:
		return -1;
	}

	inst = SF2NewInstrument(sf, name);
	if (v[0] == 0x80)
	{
		/*Drum kit: key k plays voice k of the sub-voicegroup at that voice's key*/
		if (ReadROMPtr((unsigned char*)&v[4], romLen, &subOfs))
		{
			for (k = 0; k < 128; k++)
			{
				unsigned long sv = subOfs + k * 12;
				if (sv + 12 > romLen || rom[sv] == 0x40 || rom[sv] == 0x80)
					continue;
				zones += AddVoiceZones(sv, k, k, k);
			}
		}
	}
	else if (v[0] == 0x40)
	{
		/*Key split: a key table picks the voice of the sub-voicegroup for each key*/
		if (ReadROMPtr((unsigned char*)&v[4], romLen, &subOfs) && ReadROMPtr((unsigned char*)&v[8], romLen, &mapOfs) &&
			mapOfs + 128 <= romLen)
		{
			int start = 0;
			for (k = 1; k <= 128; k++)
			{
				if (k == 128 || rom[mapOfs + k] != rom[mapOfs + start])
				{
					unsigned long sv = subOfs + rom[mapOfs + start] * 12;
					if (rom[mapOfs + start] < 128 && sv + 12 <= romLen && rom[sv] != 0x40 && rom[sv] != 0x80)
						zones += AddVoiceZones(sv, start, k - 1, -1);
					start = k;
				}
			}
		}
	}
	else
	{
		zones = AddVoiceZones(voiceOfs, 0, 127, -1);
	}

	if (zones == 0)
	{
		SF2DropInstrument(sf);
		inst = -1;
	}
	instOfs[numInstC] = voiceOfs; instIdx[numInstC] = inst; numInstC++;
	return inst;
}

int MP2KWriteSoundFont(unsigned char* romData, unsigned long romSize, const unsigned long* groups, int numGroups,
	int firstBank, const char* path, const char* name)
{
	int g, p, inst, ok, presets = 0;
	char presetName[32];

	rom = romData;
	romLen = romSize;
	numDs = numWave = numInstC = 0;
	memset(pulseIdx, 0xFF, sizeof(pulseIdx));
	noiseIdx[0] = noiseIdx[1] = -1;

	sf = SF2New(name);
	if (sf == NULL)
		return 0;

	for (g = 0; g < numGroups; g++)
	{
		for (p = 0; p < 128; p++)
		{
			unsigned long voiceOfs = groups[g] + p * 12;
			if (voiceOfs + 12 > romSize)
				break;
			inst = GetInstrument(voiceOfs);
			if (inst < 0)
				continue;
			snprintf(presetName, sizeof(presetName), "%08lX %d", OfsToPtr(groups[g]), p);
			SF2AddPreset(sf, presetName, p, firstBank + g, inst);
			presets++;
		}
	}

	ok = SF2Write(sf, path);
	if (ok)
		printf("SoundFont: %d bank(s), %d preset(s) written to %s\n", numGroups, presets, path);
	else
		printf("ERROR: Unable to write the SoundFont %s!\n", path);
	SF2Free(sf);
	sf = NULL;
	return ok;
}
