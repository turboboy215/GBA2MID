/*Nintendo Software Technology (Mario vs. Donkey Kong)*/
#ifndef MVSDK_H
#define MVSDK_H

#include "Shared.h"

#define MVSDK_VER_MVDK			1	/*Mario vs. Donkey Kong (all regions)*/

/*Effect bytes of the packed patterns*/
enum MVSDKEventTypes
{
	MVSDK_EVENT_UNKNOWN0 = 0,
	MVSDK_EVENT_XM,				/*00-0F: XM effects 0-F as they are*/
	MVSDK_EVENT_EXTRA_FINE_UP,	/*17: X1x*/
	MVSDK_EVENT_EXTRA_FINE_DOWN,/*18: X2x*/
	MVSDK_EVENT_EXTENDED,		/*19-27: E0x-EEx*/
};

unsigned int MVSDK_NOTE_MIN;		/*13 = C-0*/
unsigned int MVSDK_NOTE_MAX;
unsigned int MVSDK_NOTE_OFF;		/*key off; above it: note cut*/

/*Function prototypes*/
int MVSDKProc(const ConvContext* ctx);

#endif
