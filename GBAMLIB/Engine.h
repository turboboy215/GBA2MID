/*Engine Software*/
/*An XM player with sound effects on one software mixer*/
#ifndef ENGINE_H
#define ENGINE_H

#include "Shared.h"

/*The data format is the same in every build; the versions differ in the player (Will's research notes,
  engsoft-technical-reference.md). The version is told by the frequency table after the sine table.*/
#define ENGINE_VER_UNKNOWN	0	/*no sine and frequency table found (mixer and tables packed or elsewhere)*/
#define ENGINE_VER_1		1	/*Mr. Nutz's build: a 10835-entry u16 frequency table; notes above about 84 play garbage*/
#define ENGINE_VER_2		2	/*Ty 2's build: the same table continued by 4397 u32 entries (up to note 118)*/
#define ENGINE_VER_3		3	/*the table as u32 entries throughout*/

#define ENGINE_INS_SIZE		0x7C	/*instrument header; its sample follows*/
#define ENGINE_OLD_INS_SIZE	0x10	/*the early layout's instrument header: no envelopes or fade-out*/
#define ENGINE_MAX_BANKS	32

/*Sung vocals (Pop Idol, American Idol, Deutschland sucht den Superstar): "CCSF" files of LZ-packed phrases*/
#define ENGINE_CCSF_HEADER	0x16	/*"CCSF", 14 bytes with the phrase count (u32) at 0x12; the phrase table follows*/
#define ENGINE_CCSF_RING	0x1000	/*the decoder's window*/
#define ENGINE_VOCAL_RATE	10512	/*the games' mix rate: the phrases play one sample per output sample*/
#define ENGINE_MAX_CCSF		128

/*Effect bytes of the rows: XM's own numbers*/
enum EngineEventTypes
{
	ENGINE_EVENT_INVALID = 0,	/*24 and up: handed to the game's callback by the player; dropped*/
	ENGINE_EVENT_XM,			/*00-23: XM effects 0-Z as they are*/
};

/*Function prototypes*/
int EngineSoftProc(const ConvContext* ctx);

#endif
