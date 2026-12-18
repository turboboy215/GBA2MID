/*Nintendo (Polarium Advance/Tsuukin Hitofude/Bit Generations Digidrive)*/
#ifndef POLARIUM_H
#define POLARIUM_H

#include "Shared.h"

#define POLARIUM_VER_POLARIUM		1	/*Polarium Advance, Tsuukin Hitofude*/
#define POLARIUM_VER_DIGIDRIVE		2	/*Bit Generations Digidrive: four sample banks, more drum kits*/

/*The 11 event types of the 12-byte event records*/
enum PolariumEventTypes
{
	POLARIUM_EVENT_UNKNOWN0 = 0,
	POLARIUM_EVENT_VOICE_TYPE,
	POLARIUM_EVENT_PROGRAM,
	POLARIUM_EVENT_BEND_RANGE,
	POLARIUM_EVENT_VOL,
	POLARIUM_EVENT_PAN,
	POLARIUM_EVENT_TEMPO,
	POLARIUM_EVENT_LOOP,
	POLARIUM_EVENT_BEND,
	POLARIUM_EVENT_LFO_DEPTH,
	POLARIUM_EVENT_NOTE_OFF,
	POLARIUM_EVENT_NOTE_ON,
};

unsigned int POLARIUM_TYPE_MAX;		/*highest event type the driver has*/
unsigned int POLARIUM_TICKS_PER_MEASURE;

/*Function prototypes*/
int PolariumProc(const ConvContext* ctx);

#endif
