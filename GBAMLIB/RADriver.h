/*RADriver (by Full Fat)*/
/*Full Fat's sound driver ("RA Driver"): a software mixer with a MIDI-derived sequencer and a streamer
  of ADPCM music blocks*/
#ifndef RADRIVER_H
#define RADRIVER_H

#include "Shared.h"

/*Driver builds (Will's research notes, radriver-technical-reference.md), told by their strings*/
#define RADRIVER_VER_UNKNOWN	0
#define RADRIVER_VER_1			1	/*R1 (Punch King): ADPCM bytes as stored, a stream stops at the end of its order list*/
#define RADRIVER_VER_2			2	/*R2/R3 (Aggressive Inline, Monopoly, Pac-Man World...): ADPCM bytes XOR 0xEC, streams loop*/
#define RADRIVER_VER_N			3	/*the later branch (Need for Speed: Underground, Sudoku Fever...): as R2, no sequencer,
									  the mix rate fixed in the code*/

#define RADRIVER_SMP_ADPCM		0	/*sample types*/
#define RADRIVER_SMP_PCM8		1
#define RADRIVER_SMP_HEADER		16	/*{u8 type, 3 x 0, u32 length, u32 loop start (0 = one-shot), u32 0}, then the data*/
#define RADRIVER_PCM_RATE		11025	/*key 60 plays a PCM sample at 11025 Hz in every build*/
#define RADRIVER_MAX_BANKS		16
#define RADRIVER_MAX_STREAMS	128

/*Sequencer bytes (EventMap[status byte])*/
enum RADriverEventTypes
{
	RADRIVER_EVENT_DELTA = 0,	/*00-7F: a 15-bit big-endian wait in ticks*/
	RADRIVER_EVENT_NOTEOFF,		/*8c key velocity*/
	RADRIVER_EVENT_NOTEON,		/*9c key volume (0-255)*/
	RADRIVER_EVENT_PROGRAM,		/*Cc sample index*/
	RADRIVER_EVENT_SKIP1,		/*B1 xx, Dc xx: skipped*/
	RADRIVER_EVENT_LOOP,		/*B0: back to the song's loop point*/
	RADRIVER_EVENT_TEMPO,		/*B2 + 32-bit big-endian 16.16 ticks per frame*/
	RADRIVER_EVENT_END,			/*B3: "End Track Here" (the driver reads on)*/
	RADRIVER_EVENT_NOP,			/*An, B4-BF, En, Fn: no operands*/
};

/*Function prototypes*/
int RADriverProc(const ConvContext* ctx);

#endif
