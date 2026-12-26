/*GBAMODPlay (by Logic State)*/
/*A ProTracker/XM-style software mixer*/
#ifndef GBAMOD_H
#define GBAMOD_H

#include "Shared.h"

#define GBAMOD_VER_1		1	/*"GBAMOD1." (Pinball Challenge Deluxe): 4 channels, the module's own samples*/
#define GBAMOD_VER_2		2	/*"GBAMOD2." (Aero the Acro-Bat, Zapper, Acrobat Kid): up to 8 channels, a shared bank*/
#define GBAMOD_VER_3		3	/*"GBAMOD30" (the later games): up to 12 channels, run-length patterns, XM features*/

/*Effect bytes of the version 3 patterns (versions 1 and 2 keep ProTracker's effects as they are)*/
enum GBAMODEventTypes
{
	GBAMOD_EVENT_INVALID = 0,	/*24 and up: dropped*/
	GBAMOD_EVENT_XM,			/*00, 03-23: XM effects 0-Z as they are*/
	GBAMOD_EVENT_PORTA_UP,		/*01: 1xx; 1Fx and 1Ex are S3M-style fine and extra-fine slides on the row*/
	GBAMOD_EVENT_PORTA_DOWN,	/*02: 2xx; 2Fx and 2Ex likewise*/
};

/*Function prototypes*/
int GBAModPlayProc(const ConvContext* ctx);

#endif
