/*GBA to MIDI universal converter shell*/
/*By Will Trowbridge*/
/*Portions based on code by ValleyBell*/
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "GBA2MID.h"
#include "CRC.h"
#include "Gamelist.h"
#include "Shared.h"
#ifdef _WIN32
#include <windows.h>
#endif

#define headerSize 192
#define maxRomSize 0x02000000	/*32 MiB, the largest cart the GBA can address*/

FILE* rom;
char gameCode[5];
unsigned long crc;
unsigned long romSize;
int gameVer = 0;
int matchType = 0;
uint8_t* romData;
GameList* gameList;
const GLRom* foundROM;

/*Open Gamelist.xml from the folder the program is in, or else from the
  working directory. Returns the database, or NULL after printing why not.*/
GameList* openGameList(const char* exePath)
{
	static const char* listName = "Gamelist.xml";
	static char path[4096];
	char* slash;
	FILE* test;

	/*Next to the executable first, so the program works from any folder and
	  when a ROM is dropped onto it*/
	path[0] = '\0';
#ifdef _WIN32
	{
		DWORD length = GetModuleFileNameA(NULL, path, (DWORD)sizeof(path));
		if (length == 0 || length >= sizeof(path))
			path[0] = '\0';
	}
#endif
	if (path[0] == '\0' && strlen(exePath) < sizeof(path))
		strcpy(path, exePath);
	slash = strrchr(path, '\\');
	if (strrchr(path, '/') > slash)
		slash = strrchr(path, '/');
	if (slash != NULL && (size_t)(slash + 1 - path) + strlen(listName) < sizeof(path))
	{
		strcpy(slash + 1, listName);
		if ((test = fopen(path, "rb")) != NULL)
		{
			fclose(test);
			return gamelist_load(path, 0);
		}
	}

	/*Then the working directory*/
	if ((test = fopen(listName, "rb")) != NULL)
	{
		fclose(test);
		return gamelist_load(listName, 0);
	}

	printf("ERROR: Unable to find %s next to the program or in the current folder!\n", listName);
	return NULL;
}

/*Validate the whole database and print every warning*/
int checkDatabase(const char* path)
{
	GameList* list;
	size_t i, p, j;
	size_t programs = 0, usable = 0;

	printf("Checking %s...\n", path);
	list = gamelist_load(path, 1);
	if (list == NULL)
		return -1;

	for (i = 0; i < list->numRoms; i++)
	{
		for (p = 0; p < list->roms[i].numParts; p++)
		{
			for (j = 0; j < list->roms[i].parts[p].numPrograms; j++)
			{
				programs++;
				if (list->roms[i].parts[p].programs[j].skip == SKIP_NONE)
					usable++;
			}
		}
	}

	printf("%lu ROM(s), %lu program(s), %lu convertible once their handlers exist.\n",
		(unsigned long)list->numRoms, (unsigned long)programs, (unsigned long)usable);
	gamelist_free(list);
	return 0;
}

int main(int args, char* argv[])
{
	size_t p, j;

	printf("GBA2MID: GBA to MIDI/tracker/sample converter\n");
	if (args == 3 && strcmp(argv[1], "-check") == 0)
	{
		return checkDatabase(argv[2]);
	}
	/*options before the ROM:
	  -onesf2: one SoundFont even past 128 banks, banks selected with CC0 * 128 + CC32
	  -songsf2: MusyX, one SoundFont per song with the song's own program numbers
	  -gaxraw: GAX, plain XM instruments; sequences to instruments.txt*/
	while (args >= 3 && (strcmp(argv[1], "-onesf2") == 0 || strcmp(argv[1], "-songsf2") == 0 ||
		strcmp(argv[1], "-gaxraw") == 0))
	{
		if (strcmp(argv[1], "-onesf2") == 0)
			midiBankSingle = 1;
		else if (strcmp(argv[1], "-gaxraw") == 0)
			gaxRaw = 1;
		else
			sf2PerSong = 1;
		argv[1] = argv[0];
		argv++;
		args--;
	}
	if (args != 2)
	{
		printf("Usage: GBA2MID [-onesf2] [-songsf2] [-gaxraw] <rom>\n");
		printf("       GBA2MID -check <Gamelist.xml>   (validate the database)\n");
		printf("  -onesf2  MP2K games with more than 128 voicegroups: put every bank in <name>.sf2 and\n");
		printf("           select banks with CC0 * 128 + CC32 (needs a player that reads CC32, e.g.\n");
		printf("           FluidSynth with synth.midi-bank-select=mma). Default: 128 banks per SoundFont\n");
		printf("           (<name>.sf2, <name>_2.sf2, ...), CC0 = bank %% 128, CC32 = file number - 1.\n");
		printf("  -songsf2 MusyX: one SoundFont per song (songN.sf2) whose presets are the song's own\n");
		printf("           program numbers (bank = voice kind * 4, + 1 for the drum map). Default: one\n");
		printf("           SoundFont per sound project, program = object number.\n");
		printf("  -gaxraw  GAX: plain XM instruments from the original samples, with each instrument's\n");
		printf("           sequence written to instruments.txt. Default: instruments whose sequence\n");
		printf("           changes pitch, wave or volume are rendered per note into samples.\n");
		return -1;
	}

	if ((rom = fopen(argv[1], "rb")) == NULL)
	{
		printf("ERROR: Unable to open file %s!\n", argv[1]);
		exit(1);
	}

	/*Get size of ROM file*/
	fseek(rom, 0, SEEK_END);
	romSize = ftell(rom);
	fseek(rom, 0, SEEK_SET);
	if (romSize < headerSize || romSize > maxRomSize)
	{
		printf("ERROR: %s is not a GBA ROM (size 0x%lX)!\n", argv[1], romSize);
		fclose(rom);
		exit(1);
	}

	/*Load the whole ROM*/
	romData = (uint8_t*)malloc(romSize);
	if (romData == NULL)
	{
		printf("ERROR: Out of memory!\n");
		fclose(rom);
		exit(1);
	}
	if (fread(romData, 1, romSize, rom) != romSize)
	{
		printf("ERROR: Unable to read file %s!\n", argv[1]);
		fclose(rom);
		exit(1);
	}
	fclose(rom);

	/*Get hash of the ROM*/
	crc = crc32(0, romData, (unsigned int)romSize);

	/*Now get some information from the ROM header*/
	/*Get game code (if present)*/
	memcpy(gameCode, romData + 0xAC, 4);
	gameCode[4] = 0;

	/*Get revision/version*/
	gameVer = romData[0xBC];

	printf("ROM: game code %s, rev %d, CRC32 %08lX\n", gameCode, gameVer, crc);

	/*Get XML data*/
	gameList = openGameList(argv[0]);
	if (gameList == NULL)
	{
		free(romData);
		exit(1);
	}

	foundROM = gamelist_find(gameList, (uint32_t)crc, gameCode, (uint32_t)gameVer, &matchType);
	if (foundROM == NULL)
	{
		printf("ERROR: This ROM is not in the game list!\n");
		gamelist_free(gameList);
		free(romData);
		exit(1);
	}

	gamelist_print_rom(foundROM);

	if (!gamelist_check_rom(foundROM, romData, (uint32_t)romSize))
	{
		printf("ERROR: The game list entry for this ROM cannot be used!\n");
		gamelist_free(gameList);
		free(romData);
		exit(1);
	}

	/*Hand each program to its engine handler*/
	for (p = 0; p < foundROM->numParts; p++)
	{
		const GLPart* part = &foundROM->parts[p];

		if (part->incomplete)
			continue;
		for (j = 0; j < part->numPrograms; j++)
		{
			const GLProgram* program = &part->programs[j];

			if (program->skip != SKIP_NONE)
				continue;
			ConvertProgram(foundROM, part, program, romData, romSize);
		}
	}

	gamelist_free(gameList);
	free(romData);
	printf("The operation was successfully completed!\n");
	exit(0);
}
