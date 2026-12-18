/*Nintendo (Polarium Advance/Tsuukin Hitofude/Bit Generations Digidrive)

  The "event-list" driver of Polarium Advance (Tsuukin Hitofude in Japan) and Bit Generations
  Digidrive (polarium-digidrive-technical-reference.md). Not MP2K: every sound is a MIDI file
  flattened into one sorted list of 12-byte events {channel, velocity | end flag, measure, tick,
  type, 0, s16 parameter, key, 0 0 0}, with 192 ticks a measure (48 a quarter note).

  The program's "table" is the driver's event-handler table (11 pointers). The tables of the
  instruments follow it: sample headers (24 bytes), root keys, pans, attack rates, decay tables
  (128 each), sustain levels, release tables (128 each) and the drum maps. "songs" is the song
  table (16-byte entries) and "entries" its size; the Game Boy programs and waves follow it.
  How many programs each voice type has is read from the Program handler's range checks.

  Output, like the other engines: songN.mid for the music (priority 1), sfx/sfxN.mid for the other
  sounds (N = the sound id), the samples as WAV in samples/, and one SoundFont.
  MIDI bank/program: voice types 8-11 (sample banks) = bank type - 8, program; square 1 = bank 8,
  square 2 = 9, wave = 10, noise = 11; drum maps of types 5, 6, 7 = banks 16, 17, 18, program = kit.

  MIDI: 48 ticks per quarter note; the tempo event is the BPM at 60 frames a second (x 59.7275/60
  on hardware). Each event channel is one MIDI channel (9 is skipped while there is room).
  Velocity, volume (CC7) and the song volume (CC11) are linear in the driver and go through the
  sqrt map; pan (CC10), pitch bend with its range (RPN 0) and the LFO depth (CC1, vibrato at the
  driver's fixed 7.5 Hz) are converted. A looping song is written up to its loop end.

  SoundFont: the samples at their own rate with the driver's root key and pan, the squares (duty),
  the wave (the 16-byte wave, an octave under the squares as on the hardware) and noise. Sample
  envelopes come from the attack rate, decay table, sustain level and release table; the Game Boy
  programs' attack/decay/sustain/release are read as hardware envelope steps (1/64 s).

  Not reproduced: the square-1 sweep, the 15768 Hz resampling.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "Shared.h"
#include "Polarium.h"
#include "SF2.h"

#define POL_FRAME_HZ		59.7275
#define POL_PPQN			48
#define POL_CHANNELS		32
#define POL_MAX_INSTS		1024
#define POL_MAX_SAMPLES		2048
#define POL_PSG_AMP			3900		/*a full PSG note (volume 15, PSG at 25 %) against a full-volume sample voice*/
#define POL_NOISE_RATE		32768
#define POL_NOISE_LEN		16384
#define POL_GEN_DELAY_VIB	23
#define POL_GEN_FREQ_VIB	24
#define POL_BANK_SQ1		8
#define POL_BANK_DRUM		16

static unsigned char* rom;
static unsigned long romLen;
static int drvVers;

/*file offsets of the tables*/
static unsigned long hdrTab, rootTab, panTab, attackTab, decayTab, sustainTab, releaseTab;
static unsigned long drumTab[3], drum7KeyTab, songTab, waveTab, psgTab[4];
static int numInsts, numSongs;
static int limit[12];			/*highest program of each voice type (from the Program handler)*/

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
  Tables*/

/*A sample header that looks valid*/
static int HeaderOk(unsigned long h)
{
	unsigned long flag = U32(h), rate = U32(h + 4), len = U32(h + 16), pcm = U32(h + 20);
	return Ok(h, 24) && flag <= 1 && rate >= 4000 && rate <= 48000 && len > 0 && len < 0x1000000
		&& IsROMPtr(pcm) && Ok(ROMPtrToOfs(pcm), len);
}

/*The Program handler checks each voice type's program range: "cmp r6, #n" (types 1-7 in order);
  types 8-11 allow up to the last instrument*/
static void ReadLimits(unsigned long handler)
{
	static const int fallback[8] = { 0, 55, 10, 9, 2, 2, 0, 0 };
	int t = 1, i;
	for (i = 0; i < 12; i++)
		limit[i] = i < 8 ? fallback[i] : numInsts - 1 - (i - 8) * 128;
	if (!Ok(handler, 0x100))
		return;
	for (i = 0; i < 0x100 && t <= 7; i += 2)
	{
		unsigned int w = U16(handler + i);
		if ((w >> 8) == 0x2E)		/*cmp r6, #imm*/
			limit[t++] = (int)(w & 0xFF);
	}
}

static int FindTables(const GLProgram* program)
{
	unsigned long handlers = ROMPtrToOfs(program->table), h, a;
	int i;

	if (!IsROMPtr(program->table) || !Ok(handlers, 44) || !IsROMPtr(program->songTable))
		return 0;
	hdrTab = handlers + 44;
	for (numInsts = 0, h = hdrTab; numInsts < POL_MAX_INSTS && HeaderOk(h); numInsts++, h += 24)
		;
	if (numInsts == 0)
		return 0;
	rootTab = hdrTab + 24UL * numInsts;
	panTab = rootTab + numInsts;
	attackTab = (panTab + numInsts + 3) & ~3UL;
	decayTab = attackTab + 4UL * numInsts;
	sustainTab = decayTab + 512UL * numInsts;
	releaseTab = sustainTab + 4UL * numInsts;
	a = U32(handlers + 4);
	ReadLimits(IsROMPtr(a) ? ROMPtrToOfs(a & ~1UL) : romLen);
	drumTab[0] = releaseTab + 512UL * numInsts;							/*type 5: u16 [kit][128]*/
	drumTab[1] = drumTab[0] + 256UL * (limit[5] + 1);					/*type 6*/
	drumTab[2] = drumTab[1] + 256UL * (limit[6] + 1);					/*type 7: instrument*/
	drum7KeyTab = drumTab[2] + 256UL * (limit[7] + 1);					/*type 7: key, u8 [kit][128]*/

	songTab = ROMPtrToOfs(program->songTable);
	numSongs = (int)program->entries;
	/*the Game Boy part: 8 waves, then the programs of square 1, square 2, wave and noise (12 bytes)*/
	waveTab = songTab + 16UL * numSongs;
	while (Ok(waveTab, 16) && U32(waveTab) == 0 && U32(waveTab + 4) == 0 && U32(waveTab + 8) == 0)
		waveTab += 16;		/*padding after the song table*/
	psgTab[0] = waveTab + 128;
	for (i = 1; i < 4; i++)
		psgTab[i] = psgTab[i - 1] + 12UL * (limit[i] + 1);
	return Ok(songTab, 16UL * numSongs) && Ok(releaseTab, 512UL * numInsts);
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
} PolEv;

static PolEv* evs;
static unsigned long numEvs, capEvs, evSeq;

static void AddEv(int trk, unsigned long time, int order, const unsigned char* d, int len)
{
	if (numEvs >= capEvs)
	{
		unsigned long cap = capEvs ? capEvs * 2 : 16384;
		PolEv* bigger = (PolEv*)realloc(evs, cap * sizeof(PolEv));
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
	const PolEv* x = (const PolEv*)a;
	const PolEv* y = (const PolEv*)b;
	if (x->trk != y->trk)
		return x->trk < y->trk ? -1 : 1;
	if (x->time != y->time)
		return x->time < y->time ? -1 : 1;
	if (x->order != y->order)
		return x->order < y->order ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static void AddTempo(unsigned long time, int bpm)
{
	unsigned char e[6];
	unsigned long us;
	if (bpm <= 0)
		return;
	us = (unsigned long)(3.6e9 / (bpm * POL_FRAME_HZ) + 0.5);
	e[0] = 0xFF;
	e[1] = 0x51;
	e[2] = 3;
	e[3] = (unsigned char)(us >> 16);
	e[4] = (unsigned char)(us >> 8);
	e[5] = (unsigned char)us;
	AddEv(0, time, 1, e, 6);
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
	unsigned char hdr[14] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 0, 0, POL_PPQN };
	unsigned long i = 0;
	int t, ok = 1;
	FILE* f;

	qsort(evs, numEvs, sizeof(PolEv), CompareEvs);
	if ((f = OpenOutFile(fileName)) == NULL)
		return -1;
	hdr[11] = (unsigned char)(numTrk + 1);
	ok &= fwrite(hdr, 1, 14, f) == 14;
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
  Sequencer*/
typedef struct
{
	int used, trk, midi;
	int type, prog, vol, pan, bendRange, bend, lfo;
	unsigned char on[128];
} PolChan;

static PolChan ch[POL_CHANNELS];
static int numTrk, nextMidi;
static const int midiOrder[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15, 9 };	/*9 last*/

static void SetEventMap(void)
{
	memset(EventMap, 0, sizeof(EventMap));
	POLARIUM_TYPE_MAX = 10;
	POLARIUM_TICKS_PER_MEASURE = 192;
	EventMap[0] = POLARIUM_EVENT_VOICE_TYPE;
	EventMap[1] = POLARIUM_EVENT_PROGRAM;
	EventMap[2] = POLARIUM_EVENT_BEND_RANGE;
	EventMap[3] = POLARIUM_EVENT_VOL;
	EventMap[4] = POLARIUM_EVENT_PAN;
	EventMap[5] = POLARIUM_EVENT_TEMPO;
	EventMap[6] = POLARIUM_EVENT_LOOP;
	EventMap[7] = POLARIUM_EVENT_BEND;
	EventMap[8] = POLARIUM_EVENT_LFO_DEPTH;
	EventMap[9] = POLARIUM_EVENT_NOTE_OFF;
	EventMap[10] = POLARIUM_EVENT_NOTE_ON;
}

/*MIDI bank and program of a voice type and program*/
static void BankProgram(int type, int prog, int* bank, int* p)
{
	if (type >= 8)
	{
		int inst = prog + (type - 8) * 128;
		*bank = inst / 128;
		*p = inst % 128;
	}
	else if (type >= 5)
	{
		*bank = POL_BANK_DRUM + type - 5;
		*p = prog & 127;
	}
	else
	{
		*bank = POL_BANK_SQ1 + type - 1;
		*p = prog & 127;
	}
}

static void EmitProgram(PolChan* c, unsigned long time)
{
	int bank, p;
	BankProgram(c->type, c->prog, &bank, &p);
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 0, bank);
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 32, 0);
	AddShort(c->trk, time, 1, 0xC0 | c->midi, p, 0);
}

static void EmitBendRange(PolChan* c, unsigned long time)
{
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 101, 0);
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 100, 0);
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 6, c->bendRange);
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 38, 0);
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 101, 127);
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 100, 127);
}

static void EmitBend(PolChan* c, unsigned long time)
{
	unsigned char e[3];
	int v = c->bend + 8192;
	v = v < 0 ? 0 : v > 16383 ? 16383 : v;
	e[0] = (unsigned char)(0xE0 | c->midi);
	e[1] = (unsigned char)(v & 0x7F);
	e[2] = (unsigned char)(v >> 7);
	AddEv(c->trk, time, 1, e, 3);
}

/*LFO: depth * sin / 512 * range * 65/64 / 1024 eighth-semitones; CC1 127 = 50 cents*/
static void EmitLfo(PolChan* c, unsigned long time)
{
	double cents = c->lfo * c->bendRange * 65.0 / 8192.0 * 100.0;
	int v = (int)floor(cents * 127.0 / 50.0 + 0.5);
	AddShort(c->trk, time, 1, 0xB0 | c->midi, 1, v > 127 ? 127 : v);
}

/*First event of a channel: its own MIDI track and channel, and the driver's defaults*/
static PolChan* UseChannel(int n, int songVol)
{
	PolChan* c = &ch[n];
	if (!c->used)
	{
		c->used = 1;
		c->trk = ++numTrk;
		c->midi = midiOrder[nextMidi];
		nextMidi = (nextMidi + 1) & 15;
		AddShort(c->trk, 0, 0, 0xB0 | c->midi, 7, MidiLevel(c->vol));
		AddShort(c->trk, 0, 0, 0xB0 | c->midi, 10, c->pan + 64);
		AddShort(c->trk, 0, 0, 0xB0 | c->midi, 11, MidiLevel(songVol));
		AddShort(c->trk, 0, 0, 0xB0 | c->midi, 1, 0);
		EmitBendRange(c, 0);
		EmitProgram(c, 0);
	}
	return c;
}

static void NotesOff(unsigned long time)
{
	int n, k;
	for (n = 0; n < POL_CHANNELS; n++)
		for (k = 0; k < 128; k++)
			if (ch[n].on[k])
			{
				AddShort(ch[n].trk, time, 0, 0x80 | ch[n].midi, k, 0);
				ch[n].on[k] = 0;
			}
}

/*Convert sound id-1 = num; returns 1 written, 0 nothing, -1 error*/
static int ConvertSound(int num, const char* outPath)
{
	unsigned long e = songTab + 16UL * num, ev;
	int songVol = (int)U8(e + 1), prio = (int)U16(e + 2), n, k;
	unsigned long time = 0, endTime = 0;
	char fileName[1100];

	if (U8(e) == 0 || !IsROMPtr(U32(e + 12)))
		return 0;		/*the START/END markers and empty ids*/
	ev = ROMPtrToOfs(U32(e + 12));
	memset(ch, 0, sizeof(ch));
	for (n = 0; n < POL_CHANNELS; n++)
	{
		ch[n].type = 8;
		ch[n].vol = 127;
		ch[n].bendRange = 2;
	}
	numTrk = 0;
	nextMidi = 0;
	numEvs = 0;
	evSeq = 0;
	AddTempo(0, 150);

	for (k = 0; k < 1000000 && Ok(ev, 12); k++, ev += 12)
	{
		int chan = (int)(U8(ev) & 31), vel = (int)U8(ev + 1), type = (int)U8(ev + 4);
		int p1 = (int)(short)U16(ev + 6), key = (int)(U8(ev + 8) & 127);
		PolChan* c;

		time = (unsigned long)(U8(ev + 2) > 0 ? U8(ev + 2) - 1 : 0) * POLARIUM_TICKS_PER_MEASURE + U8(ev + 3);
		if (time < endTime)
			time = endTime;		/*times never go back*/
		endTime = time;
		if (vel & 0x80)
			break;		/*end of the song*/
		if ((unsigned int)type > POLARIUM_TYPE_MAX)
			continue;
		switch (EventMap[type])
		{
		case POLARIUM_EVENT_TEMPO:
			AddTempo(time, p1);
			break;
		case POLARIUM_EVENT_LOOP:
			if (p1 == 0)
				goto done;		/*the loop end: the song has played once*/
			break;
		default:
			c = UseChannel(chan, songVol);
			switch (EventMap[type])
			{
			case POLARIUM_EVENT_VOICE_TYPE:
				c->type = p1 < 1 ? 1 : p1 > 11 ? 11 : p1;
				if (c->prog > limit[c->type])
					c->prog = 0;
				EmitProgram(c, time);
				break;
			case POLARIUM_EVENT_PROGRAM:
				c->prog = p1 < 0 || p1 > limit[c->type] ? 0 : p1;
				EmitProgram(c, time);
				break;
			case POLARIUM_EVENT_BEND_RANGE:
				c->bendRange = p1 < 0 ? 0 : p1 > 24 ? 24 : p1;
				EmitBendRange(c, time);
				break;
			case POLARIUM_EVENT_VOL:
				c->vol = p1;
				AddShort(c->trk, time, 1, 0xB0 | c->midi, 7, MidiLevel(p1));
				break;
			case POLARIUM_EVENT_PAN:
				c->pan = p1;
				AddShort(c->trk, time, 1, 0xB0 | c->midi, 10, p1 + 64);
				break;
			case POLARIUM_EVENT_BEND:
				c->bend = p1;
				EmitBend(c, time);
				break;
			case POLARIUM_EVENT_LFO_DEPTH:
				c->lfo = p1;
				EmitLfo(c, time);
				break;
			case POLARIUM_EVENT_NOTE_OFF:
				if (c->on[key])
				{
					AddShort(c->trk, time, 0, 0x80 | c->midi, key, 0);
					c->on[key] = 0;
				}
				break;
			case POLARIUM_EVENT_NOTE_ON:
				vel &= 0x7F;
				if (vel == 0)
					break;
				if (c->on[key])
					AddShort(c->trk, time, 0, 0x80 | c->midi, key, 0);
				AddShort(c->trk, time, 2, 0x90 | c->midi, key, MidiLevel(vel));
				c->on[key] = 1;
				break;
			default:
				break;
			}
			break;
		}
	}
done:
	NotesOff(endTime);
	if (numTrk == 0)
		return 0;
	if (prio == 1)
		snprintf(fileName, sizeof(fileName), "%s/song%d.mid", outPath, num + 1);
	else
		snprintf(fileName, sizeof(fileName), "%s/sfx/sfx%d.mid", outPath, num + 1);
	return WriteMidi(fileName, numTrk);
}

/*----------------------------------------------------------------------------------------------
  Samples and SoundFont*/
static unsigned long smpKey[POL_MAX_SAMPLES];
static int smpIndex[POL_MAX_SAMPLES], numSmp;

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
	if (idx >= 0 && numSmp < POL_MAX_SAMPLES)
	{
		smpKey[numSmp] = key;
		smpIndex[numSmp++] = idx;
	}
	return idx;
}

/*Sample header of instrument i: loop flag, rate, loop start, loop end, length, PCM*/
static void SampleInfo(int i, unsigned long* pcm, unsigned long* len, unsigned long* ls, unsigned long* le, int* looped)
{
	unsigned long h = hdrTab + 24UL * i;
	*pcm = ROMPtrToOfs(U32(h + 20));
	*len = U32(h + 16);
	*ls = U32(h + 8);
	*le = U32(h + 12);
	*looped = U32(h) == 1 && *le <= *len && *ls < *le;
	if (*looped)
		*len = *le;
}

static int DumpSample(int i, const char* samplePath)
{
	unsigned long pcm, len, ls, le, k;
	unsigned char* data;
	char fileName[1100];
	int looped, ok;

	SampleInfo(i, &pcm, &len, &ls, &le, &looped);
	data = (unsigned char*)malloc(len);
	if (data == NULL)
		return 0;
	for (k = 0; k < len; k++)
		data[k] = rom[pcm + k] ^ 0x80;
	snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(pcm));
	ok = WriteWAV8(fileName, data, len, U32(hdrTab + 24UL * i + 4), looped, ls, le > 0 ? le - 1 : 0);
	free(data);
	return ok;
}

static int PcmSample(SF2File* sf, int i, int* looped)
{
	unsigned long pcm, len, ls, le, k;
	int16_t* data;
	char name[32];
	int idx;

	SampleInfo(i, &pcm, &len, &ls, &le, looped);
	if ((idx = FindSmp(pcm ^ (*looped ? 0x80000000UL : 0))) != -2)
		return idx;
	data = (int16_t*)malloc((len + 8) * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (k = 0; k < len; k++)
		data[k] = (int16_t)((signed char)rom[pcm + k] * 256);
	for (k = 0; *looped && k < 8; k++)
		data[len + k] = data[ls + (k % (le - ls))];
	snprintf(name, sizeof(name), "Smp %08lX", OfsToPtr(pcm));
	idx = SF2AddSample(sf, name, data, *looped ? len + 8 : len, U32(hdrTab + 24UL * i + 4), 60, 0, *looped ? ls : 0, *looped ? le : len);
	free(data);
	return KeepSmp(pcm ^ (*looped ? 0x80000000UL : 0), idx);
}

static int SquareSample(SF2File* sf, int duty)
{
	static const int high[4] = { 4, 8, 16, 24 };
	int16_t data[128];
	char name[32];
	int i, idx;
	if ((idx = FindSmp(0xF0000000UL | (unsigned long)duty)) != -2)
		return idx;
	for (i = 0; i < 128; i++)
		data[i] = (int16_t)((i % 32) < high[duty & 3] ? POL_PSG_AMP : -POL_PSG_AMP);
	snprintf(name, sizeof(name), "Square %d", duty & 3);
	return KeepSmp(0xF0000000UL | (unsigned long)duty, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

static int WaveSample(SF2File* sf, int w)
{
	unsigned long wave = waveTab + 16UL * (w & 7);
	int16_t data[128];
	char name[32];
	int i, j, idx;
	if ((idx = FindSmp(0xE0000000UL | (unsigned long)w)) != -2)
		return idx;
	for (i = 0; i < 4; i++)
		for (j = 0; j < 32; j++)
		{
			int n = j & 1 ? U8(wave + j / 2) & 15 : U8(wave + j / 2) >> 4;
			data[i * 32 + j] = (int16_t)((2 * n - 15) * POL_PSG_AMP / 15);
		}
	snprintf(name, sizeof(name), "Wave %d", w);
	return KeepSmp(0xE0000000UL | (unsigned long)w, SF2AddSample(sf, name, data, 128, 32 * 440, 69, 0, 0, 128));
}

/*Noise (15- or 7-bit) of a middle pitch at key 60*/
static int NoiseSample(SF2File* sf, int shortLfsr)
{
	int16_t* data;
	unsigned int lfsr = 0x7FFF;
	double freq = 524288.0 / 2 / 16, phase = 0.0;
	int i, idx;
	if ((idx = FindSmp(0xD0000000UL | (unsigned long)shortLfsr)) != -2)
		return idx;
	data = (int16_t*)malloc(POL_NOISE_LEN * sizeof(int16_t));
	if (data == NULL)
		return -1;
	for (i = 0; i < POL_NOISE_LEN; i++)
	{
		phase += freq / POL_NOISE_RATE;
		while (phase >= 1.0)
		{
			int bit = (lfsr ^ (lfsr >> 1)) & 1;
			phase -= 1.0;
			lfsr = (lfsr >> 1) | (bit << 14);
			if (shortLfsr)
				lfsr = (lfsr & ~0x40u) | (bit << 6);
		}
		data[i] = (int16_t)((lfsr & 1) ? -POL_PSG_AMP : POL_PSG_AMP);
	}
	idx = SF2AddSample(sf, shortLfsr ? "Noise 7" : "Noise 15", data, POL_NOISE_LEN, POL_NOISE_RATE, 60, 0, 0, POL_NOISE_LEN);
	free(data);
	return KeepSmp(0xD0000000UL | (unsigned long)shortLfsr, idx);
}

static int TimeCents(double sec)
{
	int tc;
	if (sec <= 0.001)
		return -12000;
	tc = (int)floor(1200.0 * log(sec) / log(2.0) + 0.5);
	return tc < -12000 ? -12000 : tc > 8000 ? 8000 : tc;
}

typedef struct
{
	double attack, decay, release;
	int sustain;		/*centibels*/
} PolEnv;

/*A linear fall to 0 in t seconds: a SoundFont (dB-linear) fall that is 40 dB down at t*/
#define POL_LIN_TO_DB	2.5

static int SustainCb(double level)
{
	if (level <= 0.0)
		return 1000;
	level = -200.0 * log10(level);
	return level < 0 ? 0 : level > 1000 ? 1000 : (int)floor(level + 0.5);
}

static void SampleEnvelope(int i, PolEnv* env)
{
	long attack = (long)U32(attackTab + 4UL * i);
	int sus = (int)U32(sustainTab + 4UL * i) & 127;
	long decay = (long)U32(decayTab + 512UL * i + 4UL * (127 - sus));
	long release = (long)U32(releaseTab + 512UL * i + 4UL * sus);
	double peak = 127.0 * 256.0, low = 127.0 * sus * 2.0;

	env->attack = attack > 0 ? peak / attack / POL_FRAME_HZ : 0.0;
	env->sustain = decay < 0 ? SustainCb(low / peak) : 0;		/*no decay rate: the level stays*/
	env->decay = 0.0;
	if (decay < 0 && low < peak)
	{
		double t = (peak - low) / -decay / POL_FRAME_HZ;
		env->decay = sus == 0 ? t * POL_LIN_TO_DB : t * 100.0 / (env->sustain / 10.0 > 1.0 ? env->sustain / 10.0 : 1.0);
	}
	/*a release rate of 0 stops the voice at once*/
	if (release < 0)
		env->release = (low > 0.0 ? low : peak) / -release / POL_FRAME_HZ * POL_LIN_TO_DB;
	else
		env->release = 0.005;
}

/*Game Boy program {duty/wave, attack, decay, sustain 0-127, release, -}: steps of 1/64 s*/
static void PsgEnvelope(unsigned long rec, PolEnv* env)
{
	int a = (int)U16(rec + 2), d = (int)U16(rec + 4), s = (int)U16(rec + 6), r = (int)U16(rec + 8);
	double level = (s > 127 ? 127 : s) / 127.0;
	env->attack = a * 15 / 64.0;
	env->sustain = d > 0 ? SustainCb(level) : SustainCb(level);
	env->decay = d > 0 ? d * 15 * (1.0 - level) / 64.0 * 100.0 / (env->sustain / 10.0 > 1.0 ? env->sustain / 10.0 : 1.0) : 0.0;
	if (d > 0 && s == 0)
		env->decay = d * 15 / 64.0 * POL_LIN_TO_DB;
	env->release = r > 0 ? r * 15 * level / 64.0 * POL_LIN_TO_DB : 0.005;
}

/*One zone: instrument i (a sample) or a Game Boy program (type 1-4, prog) for keys lo-hi;
  coarse shifts the pitch (drum maps that play another key)*/
static void AddZone(SF2File* sf, int type, int i, int lo, int hi, int coarse)
{
	PolEnv env;
	int idx, looped = 1, root = 60, pan = 0;

	if (type >= 5)
	{
		if (i < 0 || i >= numInsts)
			return;
		idx = PcmSample(sf, i, &looped);
		root = (int)U8(rootTab + i);
		pan = (signed char)U8(panTab + i);
		SampleEnvelope(i, &env);
	}
	else
	{
		unsigned long rec = psgTab[type - 1] + 12UL * i;
		int w0 = (int)U16(rec);
		if (type == 3)
		{
			idx = WaveSample(sf, w0);
			root = 69 + 12;		/*the wave channel sounds an octave under the squares*/
		}
		else if (type == 4)
			idx = NoiseSample(sf, (w0 & 8) != 0);
		else
		{
			idx = SquareSample(sf, w0 & 3);
			root = 69;
		}
		PsgEnvelope(rec, &env);
	}
	if (idx < 0)
		return;
	SF2NewInstZone(sf);
	SF2InstGenRange(sf, SF2_GEN_KEY_RANGE, lo, hi);
	if (pan != 0)
		SF2InstGen(sf, SF2_GEN_PAN, pan * 500 / 64 < -500 ? -500 : pan * 500 / 64 > 500 ? 500 : pan * 500 / 64);
	SF2InstGen(sf, POL_GEN_DELAY_VIB, -12000);
	SF2InstGen(sf, POL_GEN_FREQ_VIB, -156);		/*the driver's LFO: 8 frames a period, 7.5 Hz*/
	SF2InstGen(sf, SF2_GEN_ATTACK_VOL, TimeCents(env.attack));
	SF2InstGen(sf, SF2_GEN_DECAY_VOL, TimeCents(env.decay));
	SF2InstGen(sf, SF2_GEN_SUSTAIN_VOL, env.sustain);
	SF2InstGen(sf, SF2_GEN_RELEASE_VOL, TimeCents(env.release));
	if (coarse != 0)
		SF2InstGen(sf, SF2_GEN_COARSE_TUNE, coarse < -120 ? -120 : coarse > 120 ? 120 : coarse);
	if (type == 4)
		SF2InstGen(sf, SF2_GEN_SCALE_TUNING, 50);
	SF2InstGen(sf, SF2_GEN_SAMPLE_MODES, looped ? 1 : 0);
	SF2InstGen(sf, SF2_GEN_ROOT_KEY, root < 0 ? 0 : root > 127 ? 127 : root);
	SF2InstGen(sf, SF2_GEN_SAMPLE_ID, idx);
}

static int FinishPreset(SF2File* sf, int inst, const char* name, int bank, int prog)
{
	if (SF2InstZoneCount(sf, inst) == 0)
	{
		SF2DropInstrument(sf);
		return 0;
	}
	SF2AddPreset(sf, name, prog, bank, inst);
	return 1;
}

static int WriteSoundFont(const char* outPath, int* numPresets)
{
	char sfName[512], sf2Path[1100], name[32];
	size_t len, i;
	SF2File* sf;
	int t, p, k, inst, ok;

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
	if ((sf = SF2New(sfName)) == NULL)
		return 0;
	numSmp = 0;
	*numPresets = 0;

	/*sampled instruments: bank = instrument / 128*/
	for (k = 0; k < numInsts; k++)
	{
		snprintf(name, sizeof(name), "Inst %d", k);
		inst = SF2NewInstrument(sf, name);
		AddZone(sf, 8, k, 0, 127, 0);
		*numPresets += FinishPreset(sf, inst, name, k / 128, k % 128);
	}
	/*Game Boy programs*/
	for (t = 1; t <= 4; t++)
		for (p = 0; p <= limit[t] && p < 128; p++)
		{
			static const char* const kind[4] = { "Square1", "Square2", "Wave", "Noise" };
			snprintf(name, sizeof(name), "%s %d", kind[t - 1], p);
			inst = SF2NewInstrument(sf, name);
			AddZone(sf, t, p, 0, 127, 0);
			*numPresets += FinishPreset(sf, inst, name, POL_BANK_SQ1 + t - 1, p);
		}
	/*drum maps: key -> instrument (type 7 also -> the key it plays)*/
	for (t = 0; t < 3; t++)
		for (p = 0; p <= limit[5 + t] && p < 128; p++)
		{
			snprintf(name, sizeof(name), "Drums%d %d", 5 + t, p);
			inst = SF2NewInstrument(sf, name);
			for (k = 0; k < 128; k++)
			{
				int n = (int)U16(drumTab[t] + 256UL * p + 2UL * k), play = k;
				if (n == 0xFFFF || n >= numInsts)
					continue;
				if (t == 2)
					play = (int)U8(drum7KeyTab + 128UL * p + k);
				AddZone(sf, 8, n, k, k, play - k);
			}
			*numPresets += FinishPreset(sf, inst, name, POL_BANK_DRUM + t, p);
		}
	ok = SF2Write(sf, sf2Path);
	SF2Free(sf);
	if (ok)
		printf("SoundFont: %d preset(s) written to %s\n", *numPresets, sf2Path);
	return ok;
}

int PolariumProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	char samplePath[1100], sfxPath[1100];
	int i, songs = 0, sfx = 0, wavs = 0, presets = 0, err = 0;

	rom = ctx->romData;
	romLen = ctx->romSize;
	drvVers = program->polariumVersion == 2 ? POLARIUM_VER_DIGIDRIVE : POLARIUM_VER_POLARIUM;
	if (!FindTables(program))
	{
		printf("ERROR: Polarium sound tables at 0x%08lX/0x%08lX are not valid!\n",
			(unsigned long)program->table, (unsigned long)program->songTable);
		return -1;
	}
	printf("Polarium driver (%s): %d instrument(s), %d sound id(s)\n",
		drvVers == POLARIUM_VER_DIGIDRIVE ? "Digidrive build" : "Polarium build", numInsts, numSongs);
	SetEventMap();

	snprintf(sfxPath, sizeof(sfxPath), "%s/sfx", ctx->outPath);
	_mkdir(sfxPath);
	evs = NULL;
	numEvs = capEvs = 0;
	for (i = 0; i < numSongs; i++)
	{
		int r = ConvertSound(i, ctx->outPath);
		if (r > 0)
		{
			if (U16(songTab + 16UL * i + 2) == 1)
				songs++;
			else
				sfx++;
		}
		else if (r < 0)
			err = 1;
	}
	free(evs);
	evs = NULL;

	/*samples, once each*/
	snprintf(samplePath, sizeof(samplePath), "%s/samples", ctx->outPath);
	_mkdir(samplePath);
	for (i = 0; i < numInsts; i++)
	{
		int k, seen = 0;
		for (k = 0; k < i && !seen; k++)
			seen = U32(hdrTab + 24UL * k + 20) == U32(hdrTab + 24UL * i + 20);
		if (!seen)
			wavs += DumpSample(i, samplePath);
	}

	printf("Polarium: %d song(s), %d sound effect(s), %d sample(s)\n", songs, sfx, wavs);
	if (!WriteSoundFont(ctx->outPath, &presets))
		err = 1;
	return err ? -1 : (songs + sfx > 0);
}
