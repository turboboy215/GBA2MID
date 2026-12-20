/*MusyX (by Factor 5)*/
#ifndef MUSYX_H
#define MUSYX_H

#include "Shared.h"

/*The only GBA build of the driver (Thumb and ARM builds share the data formats)*/
#define MUSYX_VER_STD		1

/*SoundMacro opcodes (EventMap[opcode])*/
enum MusyXEventTypes
{
	MUSYX_EVENT_UNKNOWN0 = 0,
	MUSYX_EVENT_END,
	MUSYX_EVENT_VOLUME,
	MUSYX_EVENT_KEYON,
	MUSYX_EVENT_WAIT,
	MUSYX_EVENT_SILENCE,
	MUSYX_EVENT_LOOP,
	MUSYX_EVENT_PANNING,
	MUSYX_EVENT_SETPITCH,
	MUSYX_EVENT_ADDPITCH,
	MUSYX_EVENT_GOTO,
	MUSYX_EVENT_SETADSR,
	MUSYX_EVENT_STARTSAMPLE,
	MUSYX_EVENT_SAMPLEREGION,
	MUSYX_EVENT_PULSE,
	MUSYX_EVENT_FADE,
	MUSYX_EVENT_SPLITKEY,
	MUSYX_EVENT_SPLITVEL,
	MUSYX_EVENT_SPLITRND,
	MUSYX_EVENT_KEYMAP,
	MUSYX_EVENT_PLAYMACRO,
	MUSYX_EVENT_PSGDUTY,
	MUSYX_EVENT_NOISEPARAM,
	MUSYX_EVENT_PSGENV,
	MUSYX_EVENT_IFFLAG,
	MUSYX_EVENT_SCALEVOL,
	MUSYX_EVENT_SETWAVE,
	MUSYX_EVENT_OTHER,		/*modulation, priority, age, flags and key-off control: no effect on the instrument*/
};

/*Size in bytes of each SoundMacro command (opcode included), 0 = not a command*/
unsigned int MUSYX_OP_SIZE[256];

/*Function prototypes*/
int MusyXProc(const ConvContext* ctx);

#endif
