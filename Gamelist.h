/*GBA2MID ROM database (Gamelist.xml) loader*/
/*Format: gba2mid-xml-format-spec.md, version 1*/
#ifndef GAMELIST_H
#define GAMELIST_H

#include <stddef.h>
#include <stdint.h>
#include "GBA2MID.h"

/*Part types*/
#define PART_CART		0
#define PART_MULTIBOOT	1

/*Unpack codecs*/
typedef enum
{
	CODEC_LZ77,
	CODEC_HUFF,
	CODEC_RLE,
	CODEC_DIFF8,
	CODEC_DIFF16,
	CODEC_CUSTOM,		/*custom:<name>; the name is in codecName*/
	CODEC_NONE = -1		/*Unknown codec: the step is skipped with a warning*/
} CodecID;

/*MP2K variants*/
typedef enum
{
	MP2K_M4A,
	MP2K_NEO,
	MP2K_NEO_C9,
	MP2K_BITGEN,
	MP2K_SENNEN,
	MP2K_VARIANT_NONE = -1
} MP2KVariant;

/*MP2K sample extensions (bit flags for the "samples" attribute)*/
#define MP2K_SAMPLES_GS_SYNTH	0x01
#define MP2K_SAMPLES_DPCM		0x02

/*PCM sample formats*/
typedef enum
{
	PCM_S8,
	PCM_U8,
	PCM_ADPCM,
	PCM_M4A,			/*addr is an m4a WaveData header {type, rate*1024, loop start, size}; len and rate come from it*/
	PCM_FORMAT_NONE = -1
} PCMFormat;

/*Why a program will not be converted (0 = it will be)*/
#define SKIP_NONE				0
#define SKIP_INCOMPLETE			1	/*status="incomplete" on the program, part or ROM*/
#define SKIP_UNKNOWN_ENGINE		2	/*engine name not in the registry*/
#define SKIP_RESERVED_ENGINE	3	/*reserved engine without status="incomplete"*/
#define SKIP_BAD_VARIANT		4	/*MP2K variant not known*/

typedef struct
{
	uint32_t addr;
	char* name;				/*NULL if not given*/
	unsigned long line;
} GLVoicegroup;

typedef struct
{
	uint32_t index;
	char* name;
	unsigned long line;
} GLSong;

typedef struct
{
	uint32_t addr;
	char* name;				/*NULL if not given*/
	int hasChannels;
	uint32_t channels;
	int hasSamples;
	uint32_t samples;
	unsigned long line;
} GLMod;

typedef struct
{
	uint32_t addr;
	uint32_t len;			/*bytes*/
	uint32_t rate;			/*Hz*/
	PCMFormat format;
	char* codec;			/*ADPCM variant; NULL if not given*/
	int hasBlockSize;
	uint32_t blockSize;
	int hasLoop;
	uint32_t loopStart;		/*output samples*/
	uint32_t loopEnd;
	char* name;
	unsigned long line;
} GLSample;

typedef struct
{
	uint32_t id;
	int hasId;
	EngineID engine;
	char* engineName;		/*as written in the XML*/
	char* variant;			/*NULL if not given*/
	char* name;				/*NULL if not given*/
	int incomplete;			/*status="incomplete" on this element*/
	int skip;				/*SKIP_xxx*/
	unsigned long line;

	/*engine="MP2K"*/
	MP2KVariant mp2kVariant;
	uint32_t table;
	uint32_t entries;
	unsigned int sampleFlags;	/*MP2K_SAMPLES_xxx*/
	GLVoicegroup* voicegroups;
	size_t numVoicegroups;
	GLSong* songs;
	size_t numSongs;

	/*engine="MOD"*/
	GLMod* mods;
	size_t numMods;

	/*engine="PCM"*/
	GLSample* samples;
	size_t numSamples;

	/*engine="MVDK"*/
	uint32_t songTable;
	uint32_t sfxTable;
	uint32_t instruments;

	/*engine="KCEO" (song table in table/entries, as for MP2K)*/
	uint32_t banks;			/*sample bank table: numBanks pointers, then the bank-0 tune table*/
	uint32_t numBanks;
	uint32_t sampleBase;	/*sample offsets in the banks are from here*/
	uint32_t waves;			/*PSG wave patterns (16 x 16 bytes); 0 if not given*/
	int kceoLate;			/*variant="late": F5/F6 have no arguments*/
	/*older KCEO games load one sample set per song: sceneLists/sceneSizes are tables of
	  numSceneSamples pointers to sample-offset lists and their sizes in bytes, sceneSamples
	  where each set is in the ROM (the offsets count from there)*/
	uint32_t sceneLists;
	uint32_t sceneSizes;
	uint32_t numSceneSamples;
	uint32_t sceneSamples[16];

	/*engine="SMA" (Nintendo R&D2: Super Mario Advance 2-4, A Link to the Past): table = the sound
	  configuration passed to the driver's init*/
	int smaVersion;		/*1: variant="sma2" (the SMA2 driver build); 2: the later builds*/

	/*engine="POLARIUM" (Polarium Advance, Tsuukin Hitofude, Digidrive): table = the event-handler table
	  (the instrument tables follow it), songTable/entries = the song table ("songs")*/
	int polariumVersion;	/*1: Polarium build; 2: variant="digidrive"*/

	/*engine="SAKURA" (Sakura Momoko no UkiUki Carnival): table/entries = the song table, instruments =
	  the instrument banks, sampleBase ("samples") = the sample pointers, waves = the PSG waves*/
	uint32_t drumInsts;		/*drum instruments (12 per set)*/
	uint32_t drumKits;		/*drum kits (6 octaves x {kind, bank, program, -})*/
	uint32_t volEnvs;		/*volume envelopes (u32 each)*/
	uint32_t noiseTable;	/*noise register values (36)*/
	uint32_t numSamples2;	/*sample pointers ("numSamples")*/

	/*engine="MUSYX" (Factor 5): table = the sound project (its header starts 20 00 00 00)*/

	/*engine="ALPHADREAM" (Hamtaro, Mario & Luigi, Happy Trump 20): table/entries = the song table,
	  sfxTable/sfxEntries = the sound effect table, instruments = the instrument table, sampleBase
	  ("samples")/numSamples2 ("numSamples") = the sample table*/
	int alphaDrmVersion;	/*1: variant="htrr" (rev A); 2: variant="hthhg" (rev B); 3: the Mario & Luigi build (rev C)*/
	uint32_t sfxEntries;

	/*engine="RARE" (Rare: Donkey Kong Country 1-3, Banjo, Sabre Wulf...): table/entries = the song table,
	  sfxTable/sfxEntries = the sound effect table (instrument pointers)*/
	int rareVersion;		/*1: variant="old" (channel in its own byte after channel commands); 2: later builds*/

	/*engine="KHSTREAM" (the ending song of Kingdom Hearts: Chain of Memories): table = the stream's first
	  frame, decoder = the game's frame decoder (Thumb: bit 0 set), rate = the playback rate in Hz*/
	uint32_t decoder;
	uint32_t rate;
} GLProgram;

typedef struct
{
	uint32_t src;
	uint32_t dest;
	CodecID codec;
	char* codecName;		/*as written in the XML*/
	int hasSize;
	uint32_t size;
	unsigned long line;
} GLUnpack;

typedef struct
{
	uint32_t id;
	int hasId;
	char* name;				/*NULL if not given*/
	int type;				/*PART_xxx*/
	int hasFileOfs;
	uint32_t fileOfs;
	uint32_t size;			/*multiboot copy size, default 0x40000*/
	uint32_t load;			/*multiboot load address, default 0x02000000*/
	int incomplete;
	unsigned long line;

	GLUnpack* unpacks;
	size_t numUnpacks;
	GLProgram* programs;
	size_t numPrograms;
} GLPart;

typedef struct
{
	char* name;
	char gameCode[5];
	int hasGameCode;
	uint32_t rev;
	int hasRev;
	uint32_t crc32;
	int hasCrc;
	char* notes;			/*NULL if not given*/
	int incomplete;
	unsigned long line;

	GLPart* parts;
	size_t numParts;
} GLRom;

typedef struct
{
	uint32_t version;
	GLRom* roms;
	size_t numRoms;
} GameList;

/*How gamelist_find matched the ROM*/
#define MATCH_NONE		0
#define MATCH_CRC		1	/*CRC matched*/
#define MATCH_CODE		2	/*no CRC match; game code + revision matched*/

/*Load and validate the database. Prints the reason and returns NULL if the
  file is rejected. With verbose set, every warning in the file is printed.*/
GameList* gamelist_load(const char* path, int verbose);
void gamelist_free(GameList* list);

/*Find the entry for a ROM. *matchType receives MATCH_xxx. Prints a warning
  for a CRC match whose game code or revision differs, and for a fallback match.*/
const GLRom* gamelist_find(const GameList* list, uint32_t crc,
	const char* gameCode, uint32_t rev, int* matchType);

/*Check one entry against the ROM it describes: builds each part's address
  space, checks every address against it and checks the header byte of each
  <unpack> step. Prints errors and warnings; returns 0 if the entry is
  unusable for this ROM.*/
int gamelist_check_rom(const GLRom* entry, const uint8_t* romData, uint32_t romSize);

/*Print a summary of an entry (parts, programs, what will be skipped).*/
void gamelist_print_rom(const GLRom* entry);

/*Names for printing*/
const char* gamelist_engine_name(EngineID engine);
const char* gamelist_skip_reason(int skip);

#endif
