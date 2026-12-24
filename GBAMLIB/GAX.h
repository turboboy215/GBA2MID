/*GAX (Shin'en)*/
/*Shin'en GAX Sound Engine (v1.99 - 3.05A): Iridion 3D/II, Jazz Jackrabbit, Finding Nemo, Shark Tale...*/
#ifndef GAX_H
#define GAX_H

#include "Shared.h"

/*Engine generations*/
#define GAX_VER_2			2	/*v1.99d - 2.35: songs are "SoundHandler" graphs, signed PCM*/
#define GAX_VER_3			3	/*3.0+: flat 0xC8-byte song header, unsigned PCM*/

/*Pattern step forms (EventMap[first byte])*/
enum GaxEventTypes
{
	GAX_EVENT_FULL = 0,		/*00-7F: note, instrument, effect, parameter*/
	GAX_EVENT_EMPTY,		/*80: one empty row*/
	GAX_EVENT_NOTE,			/*81-F9: note + instrument*/
	GAX_EVENT_EFFECT,		/*FA-FE: effect + parameter*/
	GAX_EVENT_RUN,			/*FF n: n empty rows*/
};

/*Bytes in each step form (first byte included)*/
unsigned int GAX_STEP_SIZE[5];

/*Pattern effects*/
#define GAX_FX_PORTA_UP		1
#define GAX_FX_PORTA_DOWN	2
#define GAX_FX_TONE_PORTA	3
#define GAX_FX_SPEED2		7	/*7xy: rows alternate x and y ticks*/
#define GAX_FX_VOL_UP		10
#define GAX_FX_VOL_DOWN		11
#define GAX_FX_VOLUME		12
#define GAX_FX_BREAK		13
#define GAX_FX_EXT			14	/*EDx: note delay*/
#define GAX_FX_SPEED		15

/*Function prototypes*/
int GAXProc(const ConvContext* ctx);

#endif
