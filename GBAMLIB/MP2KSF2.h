/*AGB MediaPlayer 2000 (M4A): voicegroups to SoundFont 2 (.sf2)*/
#ifndef MP2KSF2_H
#define MP2KSF2_H

/*Write one .sf2 with one bank per voicegroup (groups[] are offsets in romData; bank = index)
  and one preset per voice. Returns 1 on success.*/
int MP2KWriteSoundFont(unsigned char* romData, unsigned long romSize, const unsigned long* groups, int numGroups,
	int firstBank, const char* path, const char* name);

/*Variant rules for the SoundFont: 1 = MP2K "neo" (Metroid / WarioWare Twisted driver):
  voice type 0x20 plays its sample in reverse, and any non-zero WaveData flags word loops*/
void MP2KSF2SetNeo(int neo);

/*Decode a compressed DirectSound sample (WaveData at ofs) to 16-bit PCM in *out (free it).
  Handles Camelot ADPCM (Mario Tennis: negative length) and Game Freak DPCM (WaveData type 1).
  Returns the number of samples, 0 if the sample is not compressed, -1 on an error.*/
long MP2KDecodeCompressed(const unsigned char* romData, unsigned long romSize, unsigned long ofs, short** out);

#endif
