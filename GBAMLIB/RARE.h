/*RARE*/
/*Rare's GBA sound driver (Donkey Kong Country 1-3, Banjo-Kazooie: Grunty's Revenge, Banjo-Pilot,
  Sabre Wulf, It's Mr. Pants...)*/
#ifndef RARE_H
#define RARE_H

#include "Shared.h"

/*Driver builds*/
#define RARE_VER_OLD		1	/*channel commands carry the MIDI channel in a byte of their own*/
#define RARE_VER_STD		2	/*the channel is the high nibble of the command byte*/

/*Track commands (EventMap[low nibble of the event byte])*/
enum RareEventTypes
{
	RARE_EVENT_TEMPO = 0,		/*24-bit microseconds per quarter note*/
	RARE_EVENT_DELTA8,
	RARE_EVENT_DELTA16,
	RARE_EVENT_DELTA24,
	RARE_EVENT_NOTEON,			/*key, velocity*/
	RARE_EVENT_NOTEOFF,			/*key, velocity (ignored)*/
	RARE_EVENT_CONTROL,			/*controller, value*/
	RARE_EVENT_PROGRAM,
	RARE_EVENT_SKIP1,			/*one byte, skipped (channel pressure slot)*/
	RARE_EVENT_PITCHBEND,		/*16-bit LE, 14-bit value, centre 8192*/
	RARE_EVENT_END,
	RARE_EVENT_NOP,
	RARE_EVENT_INVALID,
};

/*Bytes in each command (command byte included; RARE_VER_OLD adds one to channel commands)*/
unsigned int RARE_CMD_SIZE[16];

/*Instrument types*/
#define RARE_INST_SAMPLE	0x20
#define RARE_INST_SAMPLE2	0x21
#define RARE_INST_RHYTHM	0x22
#define RARE_INST_SPLIT		0x23

/*Function prototypes*/
int RareProc(const ConvContext* ctx);

#endif
