/*AGB MediaPlayer2000 (M4A) (Nintendo/Smash)*/
#ifndef MP2K_H
#define MP2K_H

#include "Shared.h"

#define MP2K_VER_STD			1
#define MP2K_VER_BITGEN			2	/*Bit Generations Dial Hex/Dotstream/Soundvoyager re-implementation*/

enum MP2KEventTypes
{
	MP2K_EVENT_UNKNOWN0 = 0,
	MP2K_EVENT_NOP,
	MP2K_EVENT_FINE,
	MP2K_EVENT_GOTO,
	MP2K_EVENT_PATT,
	MP2K_EVENT_PEND,
	MP2K_EVENT_REPT,
	MP2K_EVENT_MEMACC,
	MP2K_EVENT_PRIO,
	MP2K_EVENT_TEMPO,
	MP2K_EVENT_KEYSH,
	MP2K_EVENT_VOICE,
	MP2K_EVENT_VOL,
	MP2K_EVENT_PAN,
	MP2K_EVENT_BEND,
	MP2K_EVENT_BENDR,
	MP2K_EVENT_LFOS,
	MP2K_EVENT_LFODL,
	MP2K_EVENT_MOD,
	MP2K_EVENT_MODT,
	MP2K_EVENT_TUNE,
	MP2K_EVENT_XCMD,
	MP2K_EVENT_EOT,
	MP2K_EVENT_TIE,
	MP2K_EVENT_RNDPITCH,	/*neo-c9 C9: random pitch per note*/
};

unsigned int MP2K_STATUS_WAIT_MIN;
unsigned int MP2K_STATUS_WAIT_MAX;
unsigned int MP2K_STATUS_NOTE_MIN;
unsigned int MP2K_STATUS_NOTE_MAX;

/*Function prototypes*/
int MP2KProc(const ConvContext* ctx);

#endif
