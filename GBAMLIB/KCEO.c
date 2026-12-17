/*Konami (KCE Osaka) sound driver on the m4a mixer: Disney Sports, ESPN Great Outdoor Games,
  Power Pro Kun Pocket, J.League Pocket, Jikkyou World Soccer Pocket and others
  (kceo-driver-technical-reference.md).

  The games link Nintendo's m4a library only as the mixer. Konami's own sequencer plays songs
  of 8 tracks: 4 PSG (square 1, square 2, wave, noise) and 4 PCM. The PCM tracks play bare m4a
  WaveData samples chosen by bank and program; there are no voicegroups.

  Output, like MP2K: songN.mid for each song-table entry, the samples as WAV in samples/, and
  one SoundFont. The SoundFont is made by the MP2K SoundFont writer from voicegroups built
  in a copy of the ROM: one bank per sample bank (a plain DirectSound voice per program, the
  sample's native rate at MIDI key 60 = sequence key 36), then a PSG bank (programs 0-3
  square duty 12.5/25/50/75%, 4-19 wave patterns, 20 noise), then a drum kit bank.

  MIDI: track k plays on channel k (0-3 PSG, 4-7 PCM). Drum keys (0x50 and up on a PCM track)
  play on channel k + 6 (10-13) from the drum kit, at the same key. One sequence tick is one
  MIDI tick (24 per quarter note: the songs' common note lengths are 6, 12, 24 and 48); the
  driver advances a track by tempo / 256 ticks per frame at 62.5 Hz, which is a quarter note
  of 98304000 / tempo microseconds.

  Not converted (yet): vibrato (F1), the pitch LFO (F2), portamento (E1, E2), attack and release
  changes (DA, D6, A6-AD), the SFX table.*/
#include "pch.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>
#include "KCEO.h"
#include "MP2KSF2.h"

#define KCEO_TRACKS		8
#define KCEO_DIVISION	24
#define KCEO_MAX_TIME	(24 * 4 * 2000)	/*stop a track after about 2000 bars*/
#define KCEO_MAX_STEPS	500000
#define KCEO_DRUM_KEY	0x50
#define KCEO_BEND_RANGE	2

/*Command argument counts; KCEO_END = end of track (the driver's default handler)*/
#define KCEO_END		-1

typedef struct
{
	unsigned long time;
	int order;				/*events at the same time: 0 = note-off first, 1 = others*/
	unsigned long seq;		/*keeps the written order of the others*/
	unsigned char data[6];
	int len;
} KEvent;

static unsigned char* rom;
static unsigned long romLen;
static int lateVariant;

static KEvent* events;
static unsigned long numEvents, maxEvents, seqCounter;

/*Tempo map (the conductor track)*/
static unsigned long tempoTime[4096];
static int tempoValue[4096];
static int numTempos;

/*Sample banks*/
#define KCEO_MAX_BANKS	16
static int numBanks;
static unsigned long bankOfs[KCEO_MAX_BANKS];		/*offset array of each bank*/
static int bankCount[KCEO_MAX_BANKS];				/*programs in each bank*/
static unsigned long bankBase[KCEO_MAX_BANKS];		/*file offset the bank's sample offsets count from*/
static int sceneMode;		/*older games: each song's PCM programs come from its own sample set (bank = song)*/
static int curSong;			/*0-based song being converted*/
static unsigned long sampleBase;		/*file offset*/
static unsigned long tuneOfs;			/*bank-0 tune table*/
static unsigned long drumOfs;			/*drum map: {u16 program, s16 tune} for keys 0x50 and up*/
static int drumUsed[128];				/*drum keys the songs play*/
/*Noise drums: a noise-track key 0x50 and up starts a short sequence of its own on the noise
  channel (noiseMacros[key - 0x50]); its notes are quieter by the triggering note's velocity.
  Each (velocity, key) the songs use becomes a rendered sample.*/
#define KCEO_NOISE_CHAN	14
static unsigned long noiseMacros;		/*pointer table, 0 if not found*/
static unsigned long noiseFreqs;		/*NR43 value for each key (128 bytes), 0 if not found*/
static unsigned char noiseUsed[16][128];
static int psgReleaseUsed[8];			/*PSG fade steps the songs use*/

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

static int ArgCount(int op, int psg)
{
	if (op <= 0x93)
		return 0;
	if (op == 0x94 || op == 0x95)
		return psg ? 0 : KCEO_END;
	if (op <= 0xB0)
		return 0;
	if (op >= 0xC1 && op <= 0xC5)
		return 0;
	if (op == 0xC6 || op == 0xC0 || op == 0xD7)
		return KCEO_END;
	if ((op >= 0xD0 && op <= 0xD6) || op == 0xD8 || op == 0xD9 || op == 0xDA || op == 0xDC)
		return 1;
	if (op == 0xDB)
		return psg ? 1 : KCEO_END;
	if (op >= 0xE0 && op <= 0xE3)
		return 2;
	if (op == 0xE4)
		return 0;
	if (op == 0xF5 || op == 0xF6)
		return lateVariant ? 0 : 3;
	if (op >= 0xF0 && op <= 0xF4)
		return 3;
	return KCEO_END;
}

/*Length of the command or note at ofs, or 0 at an end of track*/
static int StepLength(unsigned long ofs, int psg)
{
	int b, n;

	if (ofs >= romLen)
		return 0;
	b = rom[ofs];
	if (b < 0x80)
		return 1 + !(b & 0x10) + !(b & 0x20) + !(b & 0x40);
	n = ArgCount(b, psg);
	return n < 0 ? 0 : 1 + n;
}

static int AddEvent(unsigned long time, int order, const unsigned char* data, int len)
{
	if (numEvents == maxEvents)
	{
		KEvent* bigger;
		unsigned long newMax = maxEvents ? maxEvents * 2 : 4096;

		bigger = (KEvent*)realloc(events, newMax * sizeof(KEvent));
		if (bigger == NULL)
			return -1;
		events = bigger;
		maxEvents = newMax;
	}
	events[numEvents].time = time;
	events[numEvents].order = order;
	events[numEvents].seq = seqCounter++;
	memcpy(events[numEvents].data, data, len);
	events[numEvents].len = len;
	numEvents++;
	return (int)(numEvents - 1);
}

static void AddCtrl(unsigned long time, int chan, int ctrl, int value)
{
	unsigned char d[3];
	d[0] = (unsigned char)(0xB0 | chan);
	d[1] = (unsigned char)ctrl;
	d[2] = (unsigned char)(value < 0 ? 0 : value > 127 ? 127 : value);
	AddEvent(time, 1, d, 3);
}

static int CompareEvents(const void* a, const void* b)
{
	const KEvent* x = (const KEvent*)a;
	const KEvent* y = (const KEvent*)b;

	if (x->time != y->time)
		return x->time < y->time ? -1 : 1;
	if (x->order != y->order)
		return x->order - y->order;
	return x->seq < y->seq ? -1 : x->seq > y->seq ? 1 : 0;
}

/*State of the MIDI channels a track writes to (cached so unchanged values are not repeated)*/
typedef struct
{
	int bank, prog, vol, pan, bend;
	int noteEv[128];		/*index of the pending note-off event of each key, -1 = none*/
} KChan;

static void ChanReset(KChan* c)
{
	int k;
	c->bank = c->prog = c->vol = c->pan = c->bend = -1;
	for (k = 0; k < 128; k++)
		c->noteEv[k] = -1;
}

static void ChanSetup(KChan* c, unsigned long time, int chan, int bank, int prog, int vol, int pan)
{
	if (c->bank != bank)
	{
		AddCtrl(time, chan, 0, bank);
		AddCtrl(time, chan, 32, 0);
		c->bank = bank;
		c->prog = -1;
	}
	if (c->prog != prog)
	{
		unsigned char d[2];
		d[0] = (unsigned char)(0xC0 | chan);
		d[1] = (unsigned char)(prog & 0x7F);
		AddEvent(time, 1, d, 2);
		c->prog = prog;
	}
	if (c->vol != vol)
	{
		AddCtrl(time, chan, 7, vol);
		c->vol = vol;
	}
	if (c->pan != pan)
	{
		AddCtrl(time, chan, 10, pan);
		c->pan = pan;
	}
}

/*Stop a key now if it is still sounding (moves its note-off earlier)*/
static void ChanCut(KChan* c, int key, unsigned long time)
{
	int e = c->noteEv[key];
	if (e >= 0 && events[e].time > time)
		events[e].time = time;
	c->noteEv[key] = -1;
}

static void NoteOn(KChan* c, int chan, int key, int vel, unsigned long time, unsigned long length)
{
	unsigned char d[3];

	ChanCut(c, key, time);
	d[0] = (unsigned char)(0x90 | chan);
	d[1] = (unsigned char)key;
	d[2] = (unsigned char)(vel < 1 ? 1 : vel);
	AddEvent(time, 1, d, 3);
	d[0] = (unsigned char)(0x80 | chan);
	d[2] = 0;
	c->noteEv[key] = AddEvent(time + length, 0, d, 3);
}

/*Pan 0-20 (10 = centre) to MIDI 0-127*/
static int PanToMidi(int pan)
{
	if (pan > 20)
		pan = 20;
	if (pan <= 10)
		return pan * 64 / 10;
	return 64 + (pan - 10) * 63 / 10;
}

static void AddTempo(unsigned long time, int tempo)
{
	if (tempo <= 0)
		return;
	if (numTempos > 0 && tempoTime[numTempos - 1] == time)
	{
		tempoValue[numTempos - 1] = tempo;
		return;
	}
	if (numTempos < (int)(sizeof(tempoTime) / sizeof(tempoTime[0])))
	{
		tempoTime[numTempos] = time;
		tempoValue[numTempos] = tempo;
		numTempos++;
	}
}

/*Convert one track (slot 0-7) at ofs. Returns the number of notes.*/
static int ConvertTrack(int slot, unsigned long ofs)
{
	int psg = slot < 4;
	int chan = slot;
	int drumChan = slot + 6;
	KChan mc, dc;
	unsigned long time = 0, pos = ofs;
	unsigned long steps = 0;
	int vel = 15, gate = 0, delta = 0, key = 0x24;
	int prog = 0, bank = sceneMode ? curSong : 0, vol = 0xFF, pan = 10, transpose = 0, fine = 0;
	int tieKey = -1, tieChan = -1;		/*MIDI key held by a gate-0 note*/
	int psgRelease = 0;					/*A6-AD: PSG fade step when a note ends (0 = cut)*/
	int lastEv = -1;					/*note-off event of the last note (for E3)*/
	unsigned long loopStart[2] = { 0, 0 };
	int loopCount[2] = { 0, 0 }, loopVol[2] = { 0, 0 }, loopPitch[2] = { 0, 0 };
	unsigned long voltaStart = 0;
	int voltaPass = 0, voltaSeen = 0;
	int notes = 0;

	ChanReset(&mc);
	ChanReset(&dc);
	if (psg)
	{
		/*PSG voices: squares 0-3 (duty), wave 4-19, noise 20*/
		prog = slot == 2 ? 4 : slot == 3 ? 20 : 2;
	}

	while (steps++ < KCEO_MAX_STEPS && time < KCEO_MAX_TIME && pos < romLen)
	{
		int b = rom[pos];

		if (b < 0x80)
		{
			int midiKey, midiChan, pitch, shift, rem, level, bendValue;
			KChan* c;

			pos++;
			vel = b & 0x0F;
			if (!(b & 0x10) && pos < romLen)
				gate = rom[pos++];
			if (!(b & 0x20) && pos < romLen)
				delta = rom[pos++];
			if (!(b & 0x40) && pos < romLen)
				key = (signed char)rom[pos++];

			level = vel * 8 + loopVol[0] + loopVol[1];

			if (slot == 3 && key >= KCEO_DRUM_KEY && noiseMacros != 0)
			{
				/*Noise drum: the rendered sound of its sequence for this velocity*/
				c = &dc;
				midiChan = KCEO_NOISE_CHAN;
				midiKey = key > 127 ? 127 : key;
				noiseUsed[vel][midiKey] = 1;
				ChanSetup(c, time, midiChan, 2 * numBanks + 2, vel, 127, PanToMidi(pan));
				bendValue = 8192;
				level = 127;
			}
			else if (!psg && key >= KCEO_DRUM_KEY)
			{
				/*Drum: the drum kit's voice for this key, at its own pitch*/
				c = &dc;
				midiChan = drumChan;
				midiKey = key > 127 ? 127 : key;
				drumUsed[midiKey] = 1;
				ChanSetup(c, time, midiChan, numBanks + 1, 0, mc.vol >= 0 ? mc.vol : MidiLevel(vol / 2), PanToMidi(pan));
				bendValue = 8192;
			}
			else
			{
				int midiBank, midiProg;

				c = &mc;
				midiChan = chan;
				pitch = transpose * 256 + fine * 4 + (loopPitch[0] + loopPitch[1]) * 8;
				if (!psg && !sceneMode && bank == 0 && prog < bankCount[0] && tuneOfs + prog * 2 + 2 <= romLen)
					pitch += (short)ReadLE16(&rom[tuneOfs + prog * 2]);
				shift = pitch >= 0 ? (pitch + 128) / 256 : -((-pitch + 127) / 256);
				rem = pitch - shift * 256;
				midiKey = key + 24 + shift;
				if (midiKey < 0)
					midiKey = 0;
				if (midiKey > 127)
					midiKey = 127;
				bendValue = 8192 + rem * 8192 / (KCEO_BEND_RANGE * 256);

				if (psg)
				{
					/*A PSG fade at note end uses the PSG bank with that release*/
					midiBank = psgRelease == 0 ? numBanks : 2 * numBanks + 2 + psgRelease;
					psgReleaseUsed[psgRelease] = 1;
					midiProg = prog;
				}
				else
				{
					midiBank = prog >= 128 ? numBanks + 2 + bank : bank;
					midiProg = prog & 0x7F;
				}
				/*The driver sets the PSG to half of its full mix level (SOUNDCNT_H bits 0-1 = 1)*/
				ChanSetup(c, time, midiChan, midiBank, midiProg, MidiLevel(psg ? vol / 4 : vol / 2), PanToMidi(pan));
			}

			if (c->bend != bendValue)
			{
				unsigned char d[3];
				d[0] = (unsigned char)(0xE0 | midiChan);
				d[1] = (unsigned char)(bendValue & 0x7F);
				d[2] = (unsigned char)((bendValue >> 7) & 0x7F);
				AddEvent(time, 1, d, 3);
				c->bend = bendValue;
			}

			if (tieKey >= 0 && tieKey == midiKey && tieChan == midiChan)
			{
				/*Tied into the same key: the note goes on without a new key-on*/
				int e = (midiChan == chan ? mc.noteEv : dc.noteEv)[midiKey];
				if (gate == 0)
				{
					if (e >= 0)
						events[e].time = 0xFFFFFFFF;
				}
				else if (e >= 0)
					events[e].time = time + gate;
				lastEv = e;
			}
			else
			{
				if (tieKey >= 0)
					ChanCut(tieChan == chan ? &mc : &dc, tieKey, time);
				NoteOn(c, midiChan, midiKey, MidiLevel(level), time, gate ? (unsigned long)gate : 0xFFFFFFFF - time);
				lastEv = c->noteEv[midiKey];
				notes++;
			}
			if (gate == 0)
			{
				tieKey = midiKey;
				tieChan = midiChan;
			}
			else
				tieKey = -1;
			time += delta;
			continue;
		}

		/*Commands*/
		{
			int n = ArgCount(b, psg);
			const unsigned char* a = &rom[pos + 1];

			if (n == KCEO_END || pos + 1 + n > romLen)
				break;
			pos += 1 + n;

			if (b <= 0x83)
			{
				if (psg)
					prog = slot == 3 ? 20 : slot == 2 ? prog : b - 0x80;
				else
					prog = 0;
			}
			else if (b <= 0x93)
			{
				if (psg)
					prog = slot == 2 ? 4 + (b - 0x84) : prog;
				else
					prog = 5;
			}
			else if (b >= 0x96 && b <= 0xA5)
				vol = (0xA5 - b) * 16;
			else if (b >= 0xA6 && b <= 0xAD && psg)
				psgRelease = b - 0xA6;
			else if (b == 0xAE)
				pan = 0;
			else if (b == 0xAF)
				pan = 20;
			else if (b == 0xB0)
				pan = 10;
			else if (b == 0xC1 || b == 0xC2)
			{
				loopStart[b - 0xC1] = pos;
				loopCount[b - 0xC1] = 0;
			}
			else if (b == 0xC4)
			{
				voltaStart = pos;
				voltaPass = 0;
				voltaSeen = 0;
			}
			else if (b == 0xC5)
			{
				/*C4 A C5 B C5 C plays A B A C*/
				voltaSeen++;
				if (voltaPass == 0 && voltaSeen == 2)
				{
					voltaPass = 1;
					voltaSeen = 0;
					pos = voltaStart;
				}
				else if (voltaPass == 1 && voltaSeen == 1)
				{
					/*Second time through A: skip B, up to and including the next C5*/
					int len;
					while ((len = StepLength(pos, psg)) > 0 && rom[pos] != 0xC5)
						pos += len;
					if (len > 0)
						pos++;
					voltaPass = 2;
				}
			}
			else if (b == 0xD0)
				AddTempo(time, a[0]);
			else if (b == 0xD1)
			{
				if (!psg)
					prog = a[0];
				else if (slot == 2)
					prog = 4 + (a[0] & 0x0F);
				else if (slot < 2)
					prog = a[0] & 3;
			}
			else if (b == 0xD2)
				vol = a[0];
			else if (b == 0xD3)
			{
				if (!psg)
					pan = a[0];
				else
					pan = a[0] == 1 ? 0 : a[0] == 2 ? 20 : 10;		/*PSG: NR51 left / right / both*/
			}
			else if (b == 0xD4)
				transpose = (signed char)a[0];
			else if (b == 0xD5)
				fine = (signed char)a[0];
			else if (b == 0xD9)
			{
				/*Rest: key-off, then wait*/
				if (tieKey >= 0)
					ChanCut(tieChan == chan ? &mc : &dc, tieKey, time);
				tieKey = -1;
				time += a[0];
			}
			else if (b == 0xDC && !psg && !sceneMode)
				bank = a[0] < numBanks ? a[0] : 0;
			else if (b == 0xE0)
			{
				vol = a[0];
				if (!psg)
					prog = a[1];
			}
			else if (b == 0xE3)
			{
				/*Tie / extend the last note: wait delta, the note ends gate ticks from now*/
				if (lastEv >= 0)
				{
					if (a[1] == 0)
						events[lastEv].time = 0xFFFFFFFF;
					else
						events[lastEv].time = time + a[1];
				}
				time += a[0];
			}
			else if (b == 0xF0)
			{
				vol = a[0];
				if (!psg)
				{
					prog = a[1];
					pan = a[2];
				}
			}
			else if (b == 0xF3 || b == 0xF4)
			{
				int l = b - 0xF3;
				if (a[0] == 0)
					break;		/*endless loop: the song's loop*/
				loopCount[l]++;
				if (loopCount[l] < a[0])
				{
					loopVol[l] += (signed char)a[1];
					loopPitch[l] += (signed char)a[2];
					pos = loopStart[l];
				}
				else
				{
					loopCount[l] = 0;
					loopVol[l] = 0;
					loopPitch[l] = 0;
				}
			}
			/*Everything else (envelope, vibrato, portamento, sweep, no-ops) is not converted*/
		}
	}

	/*End of track: notes still held stop here; others keep their length*/
	{
		unsigned long e;
		for (e = 0; e < numEvents; e++)
		{
			if (events[e].time == 0xFFFFFFFF)
				events[e].time = time;
		}
	}
	return notes;
}

/*Write the events (sorted) as one MIDI track chunk; returns 0 on a write error*/
static int WriteTrack(FILE* f, int conductor)
{
	unsigned char* buf;
	unsigned long size = 0, cap, e, last = 0;
	int ok;

	qsort(events, numEvents, sizeof(KEvent), CompareEvents);
	cap = numEvents * 10 + 1024;
	buf = (unsigned char*)malloc(cap);
	if (buf == NULL)
		return 0;
	if (conductor)
	{
		/*Bend range on every channel the song uses*/
		int ch;
		for (ch = 0; ch < 16; ch++)
		{
			unsigned char d[3];
			if (ch == 8 || ch == 9 || ch > 13)
				continue;
			d[0] = (unsigned char)(0xB0 | ch);
			d[1] = 101; d[2] = 0;
			size += WriteDeltaTime(buf, size, 0); memcpy(&buf[size], d, 3); size += 3;
			d[1] = 100; d[2] = 0;
			size += WriteDeltaTime(buf, size, 0); memcpy(&buf[size], d, 3); size += 3;
			d[1] = 6; d[2] = KCEO_BEND_RANGE;
			size += WriteDeltaTime(buf, size, 0); memcpy(&buf[size], d, 3); size += 3;
			d[1] = 38; d[2] = 0;
			size += WriteDeltaTime(buf, size, 0); memcpy(&buf[size], d, 3); size += 3;
		}
	}
	for (e = 0; e < numEvents; e++)
	{
		if (size + 16 > cap)
		{
			unsigned char* bigger;
			cap *= 2;
			bigger = (unsigned char*)realloc(buf, cap);
			if (bigger == NULL)
			{
				free(buf);
				return 0;
			}
			buf = bigger;
		}
		size += WriteDeltaTime(buf, size, events[e].time - last);
		last = events[e].time;
		memcpy(&buf[size], events[e].data, events[e].len);
		size += events[e].len;
	}
	size += WriteDeltaTime(buf, size, 0);
	buf[size++] = 0xFF;
	buf[size++] = 0x2F;
	buf[size++] = 0x00;

	{
		unsigned char hdr[8] = { 'M', 'T', 'r', 'k', 0, 0, 0, 0 };
		WriteBE32(&hdr[4], size);
		ok = fwrite(hdr, 8, 1, f) == 1 && fwrite(buf, size, 1, f) == 1;
	}
	free(buf);
	return ok;
}

/*Convert one song-table entry; returns 1 if a MIDI was written, 0 if the song is empty, -1 on an error*/
static int ConvertSong(unsigned long entryOfs, int songNum, const char* outPath)
{
	unsigned long ptrs[KCEO_TRACKS];
	int notes[KCEO_TRACKS];
	KEvent* trackEvents[KCEO_TRACKS];
	unsigned long trackCount[KCEO_TRACKS];
	int t, used = 0, total = 0;
	char fileName[1100];
	FILE* f;
	int ok = 1;

	for (t = 0; t < KCEO_TRACKS; t++)
	{
		trackEvents[t] = NULL;
		trackCount[t] = 0;
		notes[t] = 0;
		if (!ReadROMPtr(&rom[entryOfs + t * 4], romLen, &ptrs[t]))
			ptrs[t] = 0xFFFFFFFF;
	}

	numTempos = 0;
	AddTempo(0, 0x80);
	for (t = 0; t < KCEO_TRACKS; t++)
	{
		if (ptrs[t] == 0xFFFFFFFF)
			continue;
		events = NULL;
		numEvents = maxEvents = 0;
		seqCounter = 0;
		curSong = songNum - 1;
		notes[t] = ConvertTrack(t, ptrs[t]);
		trackEvents[t] = events;
		trackCount[t] = numEvents;
		total += notes[t];
		if (notes[t] > 0)
			used++;
	}
	if (total == 0)
	{
		for (t = 0; t < KCEO_TRACKS; t++)
			free(trackEvents[t]);
		return 0;
	}

	snprintf(fileName, sizeof(fileName), "%s/song%d.mid", outPath, songNum);
	f = OpenOutFile(fileName);
	if (f == NULL)
	{
		printf("ERROR: Unable to write to file song%d.mid!\n", songNum);
		for (t = 0; t < KCEO_TRACKS; t++)
			free(trackEvents[t]);
		return -1;
	}

	{
		unsigned char hdr[14] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 0, 0, KCEO_DIVISION };
		WriteBE16(&hdr[10], used + 1);
		ok &= fwrite(hdr, 14, 1, f) == 1;
	}

	/*Conductor: tempo map*/
	events = NULL;
	numEvents = maxEvents = 0;
	seqCounter = 0;
	{
		int i;
		for (i = 0; i < numTempos; i++)
		{
			unsigned long us = 98304000UL / (unsigned long)tempoValue[i];
			unsigned char d[6] = { 0xFF, 0x51, 0x03, 0, 0, 0 };
			WriteBE24(&d[3], us);
			AddEvent(tempoTime[i], 1, d, 6);
		}
	}
	ok &= WriteTrack(f, 1);
	free(events);

	for (t = 0; t < KCEO_TRACKS; t++)
	{
		if (notes[t] > 0)
		{
			events = trackEvents[t];
			numEvents = maxEvents = trackCount[t];
			ok &= WriteTrack(f, 0);
		}
		free(trackEvents[t]);
	}
	events = NULL;
	numEvents = maxEvents = 0;
	fclose(f);
	if (!ok)
	{
		printf("ERROR: Unable to write to file song%d.mid!\n", songNum);
		return -1;
	}
	return 1;
}

/*m4a WaveData at ofs (16-byte header, signed 8-bit data) to samples/sample_XXXXXXXX.wav*/
static int DumpSample(unsigned long ofs, const char* samplePath)
{
	unsigned long rate, loopStart, length, i;
	int loop;
	unsigned char* data;
	char fileName[1100];
	int ok;

	if (ofs + 16 > romLen)
		return 0;
	loop = ReadLE16(&rom[ofs + 2]) == 0x4000;
	rate = (ReadLE32(&rom[ofs + 4]) + 512) / 1024;
	loopStart = ReadLE32(&rom[ofs + 8]);
	length = ReadLE32(&rom[ofs + 12]);
	if (ReadLE16(&rom[ofs]) != 0 || length == 0 || length > romLen - ofs - 16 || rate < 500 || rate > 200000)
		return 0;
	if (loopStart >= length)
		loop = 0;
	data = (unsigned char*)malloc(length);
	if (data == NULL)
		return 0;
	for (i = 0; i < length; i++)
		data[i] = rom[ofs + 16 + i] ^ 0x80;
	snprintf(fileName, sizeof(fileName), "%s/sample_%08lX.wav", samplePath, OfsToPtr(ofs));
	ok = WriteWAV8(fileName, data, length, rate, loop, loopStart, length - 1);
	free(data);
	return ok;
}

static void PutVoice(unsigned char* v, int type, int key, unsigned long data, int a, int d, int s, int r)
{
	v[0] = (unsigned char)type;
	v[1] = (unsigned char)key;
	v[2] = 0;
	v[3] = 0;
	WriteLE32(&v[4], data);
	v[8] = (unsigned char)a;
	v[9] = (unsigned char)d;
	v[10] = (unsigned char)s;
	v[11] = (unsigned char)r;
}

/*The SoundFont's voicegroups and the samples they use are built in a separate buffer laid out
  like a small ROM (any ROM size works, also 32 MB multi-carts)*/
static unsigned char* sfBuf;
static unsigned long sfLen, sfCap;
static unsigned long copiedFrom[2048], copiedTo[2048];
static int numCopied;

static int SfReserve(unsigned long need);

/*Copy a WaveData (header and data) into the buffer once; returns its offset there, 0 if invalid*/
static unsigned long CopySample(unsigned long smp)
{
	unsigned long length, need;
	int c;

	if (smp + 16 > romLen || ReadLE16(&rom[smp]) != 0)
		return 0;
	length = ReadLE32(&rom[smp + 12]);
	if (length == 0 || length > romLen - smp - 16)
		return 0;
	for (c = 0; c < numCopied; c++)
		if (copiedFrom[c] == smp)
			return copiedTo[c];
	if (numCopied >= (int)(sizeof(copiedFrom) / sizeof(copiedFrom[0])))
		return 0;
	need = sfLen + ((16 + length + 3) & ~3UL);
	if (!SfReserve(need))
		return 0;
	memcpy(&sfBuf[sfLen], &rom[smp], 16 + length);
	copiedFrom[numCopied] = smp;
	copiedTo[numCopied] = sfLen;
	numCopied++;
	sfLen = need;
	return copiedTo[numCopied - 1];
}

/*Grow the SoundFont buffer to hold need bytes; returns 0 if it cannot*/
static int SfReserve(unsigned long need)
{
	if (need > 0x01FFFFFF)
		return 0;
	if (need > sfCap)
	{
		unsigned long cap = sfCap * 2;
		unsigned char* bigger;
		while (cap < need)
			cap *= 2;
		bigger = (unsigned char*)realloc(sfBuf, cap);
		if (bigger == NULL)
			return 0;
		sfBuf = bigger;
		sfCap = cap;
	}
	return 1;
}

#define NOISE_RATE		32768		/*the GBA's sound output rate*/
#define NOISE_MAX_LEN	(NOISE_RATE * 2)

/*Render a noise drum as the driver plays it: the sequence at noiseMacros[key - 0x50] runs on
  the noise channel; each note sets the volume to its velocity minus the attenuation (0x96-0xA5)
  minus the triggering velocity, and NR43 from the key; when a note's gate ends the channel is
  cut, or fades with the hardware envelope at the step set by A6-AD; the end of the sequence
  cuts it. Point-sampled at 32768 Hz like the hardware's output, at the PSG's half mix level.
  Returns the WaveData's offset in the SoundFont buffer, 0 if there is none.*/
static unsigned long RenderNoiseDrum(int trigVel, int key)
{
	static signed char pcm[NOISE_MAX_LEN];
	unsigned long seq, pos, hdr;
	unsigned long n = 0, end = 0;
	double tickLen = 256.0 / (62.5 * 255.0);
	int nvel = 15, gate = 0, delta = 0, nkey = 0x24, atten = 0, relStep = 0, transpose = 0;
	int steps = 0;
	unsigned long lfsr = 0x7FFF;
	double clock = 0.0, phase = 0.0, envPhase = 0.0;
	int volume = 0, width7 = 0, fading = 0;

	if (noiseMacros == 0 || noiseMacros + (key - KCEO_DRUM_KEY) * 4 + 4 > romLen ||
		!ReadROMPtr(&rom[noiseMacros + (key - KCEO_DRUM_KEY) * 4], romLen, &seq))
		return 0;

	pos = seq;
	while (steps++ < 1000 && pos < romLen && n < NOISE_MAX_LEN)
	{
		int b = rom[pos];
		if (b < 0x80)
		{
			unsigned long gateEnd, noteEnd, i;
			int k, f;
			pos++;
			nvel = b & 0x0F;
			if (!(b & 0x10) && pos < romLen)
				gate = rom[pos++];
			if (!(b & 0x20) && pos < romLen)
				delta = rom[pos++];
			if (!(b & 0x40) && pos < romLen)
				nkey = (signed char)rom[pos++];

			volume = nvel - atten - trigVel;
			volume = volume < 0 ? 0 : volume > 15 ? 15 : volume;
			fading = 0;
			envPhase = 0.0;
			k = (nkey + transpose) & 0x7F;
			f = noiseFreqs != 0 ? rom[noiseFreqs + k] : 0;
			width7 = (f & 0x08) != 0;
			lfsr = width7 ? 0x7F : 0x7FFF;
			/*LFSR clock 524288 / r / 2^(s+1) Hz, r = 0 counting as 0.5; s >= 14 stops it*/
			clock = (f >> 4) >= 14 ? 0.0 : 524288.0 / ((f & 7) == 0 ? 0.5 : (double)(f & 7)) / (double)(2UL << (f >> 4));

			gateEnd = gate == 0 ? 0xFFFFFFFFUL : n + (unsigned long)(gate * tickLen * NOISE_RATE + 0.5);
			noteEnd = n + (unsigned long)(delta * tickLen * NOISE_RATE + 0.5);
			if (delta == 0)
				continue;
			for (i = n; i < noteEnd && i < NOISE_MAX_LEN; i++)
			{
				int out;
				if (i >= gateEnd && !fading)
				{
					if (relStep == 0)
						volume = 0;
					fading = 1;
				}
				if (fading && relStep != 0 && volume > 0)
				{
					envPhase += 64.0 / relStep / NOISE_RATE;
					while (envPhase >= 1.0 && volume > 0)
					{
						envPhase -= 1.0;
						volume--;
					}
				}
				phase += clock / NOISE_RATE;
				while (phase >= 1.0)
				{
					unsigned long bit = (lfsr ^ (lfsr >> 1)) & 1;
					phase -= 1.0;
					lfsr = (lfsr >> 1) | (bit << (width7 ? 6 : 14));
				}
				out = (lfsr & 1) ? -volume * 2 : volume * 2;
				pcm[i] = (signed char)out;
				if (volume > 0)
					end = i + 1;
			}
			n = i;
			continue;
		}
		{
			int na = ArgCount(b, 1);
			if (na == KCEO_END || pos + 1 + na > romLen)
				break;
			if (b >= 0x96 && b <= 0xA5)
				atten = b - 0x96;
			else if (b >= 0xA6 && b <= 0xAD)
				relStep = b - 0xA6;
			else if (b == 0xD0 && rom[pos + 1] != 0)
				tickLen = 256.0 / (62.5 * rom[pos + 1]);
			else if (b == 0xD4)
				transpose = (signed char)rom[pos + 1];
			else if (b == 0xD9)
			{
				/*rest*/
				unsigned long restEnd = n + (unsigned long)(rom[pos + 1] * tickLen * NOISE_RATE + 0.5), i;
				for (i = n; i < restEnd && i < NOISE_MAX_LEN; i++)
					pcm[i] = 0;
				n = i;
			}
			pos += 1 + na;
		}
	}
	/*the sequence's end (or its last note) cuts the channel; a fade past it is not heard*/
	if (end == 0)
		return 0;
	if (end < 16)
		end = 16;

	hdr = sfLen;
	if (!SfReserve(sfLen + ((16 + end + 3) & ~3UL)))
		return 0;
	WriteLE16(&sfBuf[hdr], 0);
	WriteLE16(&sfBuf[hdr + 2], 0);
	WriteLE32(&sfBuf[hdr + 4], NOISE_RATE * 1024UL);
	WriteLE32(&sfBuf[hdr + 8], 0);
	WriteLE32(&sfBuf[hdr + 12], end);
	memcpy(&sfBuf[hdr + 16], pcm, end);
	sfLen += (16 + end + 3) & ~3UL;
	return hdr;
}

static int WriteSoundFont(const char* outPath, unsigned long wavesOfs)
{
	unsigned long groupsOfs[2 * KCEO_MAX_BANKS + 10];
	unsigned long noiseSub = 0;
	int numGroups, b, p, k, ok;
	unsigned long drumSub, wavesCopy = 0, to;
	char sfName[512], sf2Path[1100];
	size_t len, i;

	/*Groups: sample banks, PSG, drum kit, then the programs 128-255 of each bank; then the
	  drum kit's voices, the PSG wave patterns and the samples*/
	numGroups = numBanks + 2 + numBanks + 1 + 7;
	sfCap = (unsigned long)(numGroups + 1 + 16) * 128 * 12 + 256 + 0x100000;
	sfBuf = (unsigned char*)malloc(sfCap);
	if (sfBuf == NULL)
		return 0;
	memset(sfBuf, 0xFF, (numGroups + 1) * 128 * 12);
	sfLen = (unsigned long)(numGroups + 1) * 128 * 12;
	numCopied = 0;
	for (b = 0; b < numGroups; b++)
		groupsOfs[b] = (unsigned long)b * 128 * 12;
	drumSub = (unsigned long)numGroups * 128 * 12;
	if (noiseMacros != 0)
	{
		/*16 noise drum kits (one per triggering velocity) after the drum kit's voices*/
		noiseSub = sfLen;
		memset(&sfBuf[noiseSub], 0xFF, 16 * 128 * 12);
		sfLen += 16 * 128 * 12;
	}
	if (wavesOfs != 0 && wavesOfs + 256 <= romLen)
	{
		wavesCopy = sfLen;
		memcpy(&sfBuf[sfLen], &rom[wavesOfs], 256);
		sfLen += 256;
	}

	for (b = 0; b < numBanks; b++)
	{
		for (p = 0; p < bankCount[b] && p < 256; p++)
		{
			unsigned long ofs = ReadLE32(&rom[bankOfs[b] + p * 4]);
			unsigned long g = p < 128 ? groupsOfs[b] : groupsOfs[numBanks + 2 + b];
			if (ofs >= romLen || (to = CopySample(bankBase[b] + ofs)) == 0)
				continue;
			PutVoice(&sfBuf[g + (p & 127) * 12], 0x00, 60, OfsToPtr(to), 0xFF, 0x00, 0xFF, 0xE9);
		}
	}

	/*PSG: the driver silences a channel at once when its note ends (no release)*/
	for (p = 0; p < 4; p++)
		PutVoice(&sfBuf[groupsOfs[numBanks] + p * 12], 0x02, 60, p, 0, 0, 15, 0);
	if (wavesCopy != 0)
	{
		for (p = 0; p < 16; p++)
			PutVoice(&sfBuf[groupsOfs[numBanks] + (4 + p) * 12], 0x03, 60, OfsToPtr(wavesCopy + p * 16), 0, 0, 15, 0);
	}
	PutVoice(&sfBuf[groupsOfs[numBanks] + 20 * 12], 0x04, 60, 0, 0, 0, 15, 0);
	PutVoice(&sfBuf[groupsOfs[numBanks] + 21 * 12], 0x04, 60, 1, 0, 0, 15, 0);
	/*The same PSG voices fading out at note end, one bank for each step 1-7 of A6-AD (the
	  hardware envelope lowers the volume one step every n/64 s; MP2K's release counts frames)*/
	for (b = 1; b <= 7; b++)
	{
		unsigned long g = groupsOfs[2 * numBanks + 2 + b];
		for (p = 0; p < 22 && psgReleaseUsed[b]; p++)
		{
			unsigned char* v = &sfBuf[groupsOfs[numBanks] + p * 12];
			if (v[0] == 0xFF)
				continue;
			memcpy(&sfBuf[g + p * 12], v, 12);
			sfBuf[g + p * 12 + 11] = (unsigned char)b;
		}
	}

	/*Drum kit: program 0 = a kit whose key k plays the drum map's entry k - 0x50.
	  The driver reads the entry as {u8 program (bank 0), s16 tune at +2} and plays it at
	  sequence key 0x18 (MIDI 48) plus the tune. Keys past the end of a game's map read
	  whatever follows it, as on the GBA (Power Pro Kun Pocket 1 & 2 does this).*/
	PutVoice(&sfBuf[groupsOfs[numBanks + 1]], 0x80, 0, OfsToPtr(drumSub), 0, 0, 0, 0);
	for (k = KCEO_DRUM_KEY; k < 128; k++)
	{
		unsigned long e = drumOfs + (k - KCEO_DRUM_KEY) * 4;
		unsigned long ofs;
		int prog, tune, playKey;

		if (!drumUsed[k] || e + 4 > romLen)
			continue;
		prog = rom[e];
		tune = (short)ReadLE16(&rom[e + 2]);
		playKey = 48 + (tune >= 0 ? (tune + 128) / 256 : -((-tune + 127) / 256));
		if (bankOfs[0] + prog * 4 + 4 > romLen)
			continue;
		ofs = ReadLE32(&rom[bankOfs[0] + prog * 4]);
		if (sceneMode || ofs >= romLen || (to = CopySample(bankBase[0] + ofs)) == 0)
			continue;
		playKey = playKey < 0 ? 0 : playKey > 127 ? 127 : playKey;
		PutVoice(&sfBuf[drumSub + k * 12], 0x00, playKey, OfsToPtr(to), 0xFF, 0x00, 0xFF, 0xE9);
	}

	/*Noise drums: bank 2 * numBanks + 2, program = triggering velocity, key = sequence key.
	  The voice has no release: the rendered sound ends by itself.*/
	if (noiseMacros != 0)
	{
		int v;
		for (v = 0; v < 16; v++)
		{
			int any = 0;
			for (k = KCEO_DRUM_KEY; k < 128; k++)
			{
				unsigned long smp;
				if (!noiseUsed[v][k] || (smp = RenderNoiseDrum(v, k)) == 0)
					continue;
				PutVoice(&sfBuf[noiseSub + (v * 128 + k) * 12], 0x00, 60, OfsToPtr(smp), 0xFF, 0x00, 0xFF, 0xFF);
				any = 1;
			}
			if (any)
				PutVoice(&sfBuf[groupsOfs[2 * numBanks + 2] + v * 12], 0x80, 0, OfsToPtr(noiseSub + v * 128 * 12), 0, 0, 0, 0);
		}
	}

	/*SoundFont named after the output folder, as for MP2K*/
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

	MP2KSF2SetNeo(0);
	ok = MP2KWriteSoundFont(sfBuf, sfLen, groupsOfs, numGroups, 0, sf2Path, sfName);
	free(sfBuf);
	sfBuf = NULL;
	return ok;
}

/*Find the PSG wave patterns: the driver loads them with the literals 0x04000070 (NR30),
  the table, 0x04000090 (wave RAM)*/
static unsigned long FindWaves(void)
{
	unsigned long i;

	for (i = 0; i + 12 <= romLen; i += 4)
	{
		unsigned long w;
		if (ReadLE32(&rom[i]) != 0x04000070 || ReadLE32(&rom[i + 8]) != 0x04000090)
			continue;
		if (ReadROMPtr(&rom[i + 4], romLen, &w) && w + 256 <= romLen)
			return w;
	}
	return 0;
}

/*The noise drum sequences: the driver's literal next to the code
  "sub r1,#0x50; lsl r1,r1,#2; add r1,r1,r2; ldr r1,[r1]". Multi-game carts have one driver per
  game: the table nearest after this game's sample banks is the one.*/
static unsigned long FindNoiseMacros(unsigned long banksOfs)
{
	static const unsigned char code[8] = { 0x50, 0x39, 0x89, 0x00, 0x89, 0x18, 0x09, 0x68 };
	unsigned long i, best = 0;

	for (i = 12; i + 8 <= romLen; i += 2)
	{
		unsigned long j;
		if (memcmp(&rom[i], code, 8) != 0)
			continue;
		for (j = i - 2; j + 12 > i; j -= 2)
		{
			unsigned int h = ReadLE16(&rom[j]);
			unsigned long lit, t;
			if ((h >> 8) != 0x4A)
				continue;
			lit = ((j + 4) & ~3UL) + (h & 0xFF) * 4;
			if (lit + 4 <= romLen && ReadROMPtr(&rom[lit], romLen, &t) && t > banksOfs && (best == 0 || t < best))
				best = t;
			break;
		}
	}
	return best;
}

/*The noise NR43 table: 128 bytes whose keys 0x40-0x5F run 24 23 23 22 22 21 21 20 17 16 ...*/
static unsigned long FindNoiseFreqs(void)
{
	static const unsigned char sig[16] = { 0x24, 0x23, 0x23, 0x22, 0x22, 0x21, 0x21, 0x20,
		0x17, 0x16, 0x15, 0x15, 0x14, 0x13, 0x13, 0x12 };
	unsigned long i;
	for (i = 0x40; i + 0x40 <= romLen; i++)
		if (memcmp(&rom[i], sig, 16) == 0)
			return i - 0x40;
	return 0;
}

int KCEOProc(const ConvContext* ctx)
{
	const GLProgram* program = ctx->program;
	unsigned long tableOfs, banksOfs, wavesOfs = 0;
	char samplePath[1100];
	int b, p, songs = 0, wavs = 0, err = 0;
	unsigned long s;

	rom = ctx->romData;
	romLen = ctx->romSize;
	lateVariant = program->kceoLate;

	tableOfs = ROMPtrToOfs(program->table);
	banksOfs = ROMPtrToOfs(program->banks);
	sampleBase = ROMPtrToOfs(program->sampleBase);
	numBanks = (int)program->numBanks;
	if (tableOfs + program->entries * 32 > romLen || banksOfs + numBanks * 4 > romLen || sampleBase >= romLen || numBanks > 8)
	{
		printf("ERROR: KCEO tables are outside the ROM!\n");
		return -1;
	}

	/*Banks: offset arrays back to back, the last one ends at the bank table; the bank-0 tune
	  table follows the bank table and the drum map follows the tune table*/
	for (b = 0; b < numBanks; b++)
	{
		unsigned long next;
		if (!ReadROMPtr(&rom[banksOfs + b * 4], romLen, &bankOfs[b]))
		{
			printf("ERROR: KCEO sample bank %d pointer is invalid!\n", b);
			return -1;
		}
		if (b + 1 < numBanks)
		{
			if (!ReadROMPtr(&rom[banksOfs + (b + 1) * 4], romLen, &next))
				next = banksOfs;
		}
		else
			next = banksOfs;
		bankCount[b] = next > bankOfs[b] ? (int)((next - bankOfs[b]) / 4) : 0;
		if (bankCount[b] > 256)
			bankCount[b] = 256;
	}
	tuneOfs = banksOfs + numBanks * 4;
	drumOfs = tuneOfs + bankCount[0] * 2;
	memset(drumUsed, 0, sizeof(drumUsed));
	memset(noiseUsed, 0, sizeof(noiseUsed));
	memset(psgReleaseUsed, 0, sizeof(psgReleaseUsed));
	noiseMacros = FindNoiseMacros(banksOfs);
	noiseFreqs = noiseMacros != 0 ? FindNoiseFreqs() : 0;
	for (b = 0; b < numBanks; b++)
		bankBase[b] = sampleBase;

	/*Older games (ESPN International Winter Sports, Hyper Sports 2002 Winter): the game loads
	  one small sample set for each song with its event; the song's PCM programs index it.
	  Each set becomes the bank of its song: sceneLists[k] points to its u32 sample offsets,
	  sceneSizes[k] is their size in bytes, sceneSamples[k] is where the set is in the ROM.*/
	sceneMode = program->numSceneSamples > 0;
	if (sceneMode)
	{
		unsigned long lists = ROMPtrToOfs(program->sceneLists), sizes = ROMPtrToOfs(program->sceneSizes);
		numBanks = (int)program->numSceneSamples;
		if (numBanks > KCEO_MAX_BANKS)
			numBanks = KCEO_MAX_BANKS;
		for (b = 0; b < numBanks; b++)
		{
			unsigned long size;
			if (lists + b * 4 + 4 > romLen || sizes + b * 4 + 4 > romLen || !ReadROMPtr(&rom[lists + b * 4], romLen, &bankOfs[b]))
			{
				printf("ERROR: KCEO scene sample list %d is invalid!\n", b);
				return -1;
			}
			size = ReadLE32(&rom[sizes + b * 4]);
			bankCount[b] = size / 4 > 128 ? 128 : (int)(size / 4);
			bankBase[b] = ROMPtrToOfs(program->sceneSamples[b]);
			if (bankOfs[b] + bankCount[b] * 4 > romLen || bankBase[b] >= romLen)
				bankCount[b] = 0;
		}
	}

	if (program->waves != 0)
		wavesOfs = ROMPtrToOfs(program->waves);
	else
		wavesOfs = FindWaves();

	/*Samples*/
	snprintf(samplePath, sizeof(samplePath), "%s/samples", ctx->outPath);
	_mkdir(samplePath);
	for (b = 0; b < numBanks; b++)
	{
		for (p = 0; p < bankCount[b]; p++)
		{
			unsigned long ofs = bankBase[b] + ReadLE32(&rom[bankOfs[b] + p * 4]);
			int done = 0, b2, p2;
			/*Once per sample*/
			for (b2 = 0; b2 <= b && !done; b2++)
				for (p2 = 0; p2 < (b2 == b ? p : bankCount[b2]) && !done; p2++)
					if (bankBase[b2] + ReadLE32(&rom[bankOfs[b2] + p2 * 4]) == ofs)
						done = 1;
			if (!done)
				wavs += DumpSample(ofs, samplePath);
		}
	}

	/*Songs*/
	for (s = 0; s < program->entries; s++)
	{
		int r = ConvertSong(tableOfs + s * 32, (int)s + 1, ctx->outPath);
		if (r > 0)
			songs++;
		else if (r < 0)
			err = 1;
	}
	for (b = 0, p = 0; p < 128; p++)
		b += drumUsed[p];
	printf("KCEO: %d song(s), %d sample(s), %d drum key(s)%s\n", songs, wavs, b,
		wavesOfs ? "" : ", no PSG wave table found");

	if (!WriteSoundFont(ctx->outPath, wavesOfs))
		err = 1;
	return err ? -1 : (songs + wavs > 0);
}
