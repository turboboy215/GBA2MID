/*SoundFont 2.01 (.sf2) writer*/
#ifndef SF2_H
#define SF2_H

#include <stdint.h>

/*Generator numbers (SoundFont 2.01 spec, section 8.1.2)*/
#define SF2_GEN_PAN				17
#define SF2_GEN_ATTACK_VOL		34
#define SF2_GEN_HOLD_VOL		35
#define SF2_GEN_DECAY_VOL		36
#define SF2_GEN_SUSTAIN_VOL		37
#define SF2_GEN_RELEASE_VOL		38
#define SF2_GEN_INSTRUMENT		41
#define SF2_GEN_KEY_RANGE		43
#define SF2_GEN_ATTENUATION		48
#define SF2_GEN_COARSE_TUNE		51
#define SF2_GEN_FINE_TUNE		52
#define SF2_GEN_SAMPLE_ID		53
#define SF2_GEN_SAMPLE_MODES	54
#define SF2_GEN_SCALE_TUNING	56
#define SF2_GEN_ROOT_KEY		58

typedef struct SF2File SF2File;

SF2File* SF2New(const char* name);
void SF2Free(SF2File* sf);

/*Add a mono 16-bit sample; returns its index or -1. Loop points are in sample frames.*/
int SF2AddSample(SF2File* sf, const char* name, const int16_t* data, uint32_t length, uint32_t rate,
	int rootKey, int correction, uint32_t loopStart, uint32_t loopEnd);

/*Instruments: start one, then add zones; a zone's generators follow SF2ZoneGen calls.
  Add SF2_GEN_KEY_RANGE first and SF2_GEN_SAMPLE_ID last in each zone (spec order).*/
int SF2NewInstrument(SF2File* sf, const char* name);
void SF2NewInstZone(SF2File* sf);
void SF2InstGen(SF2File* sf, int oper, int amount);
void SF2InstGenRange(SF2File* sf, int oper, int lo, int hi);
/*A modulator in the current zone (spec section 8.2): src/amtSrc are modulator source words,
  e.g. 0x0081 = CC1 linear unipolar; an instrument modulator with the same source, destination and
  amount source as a default one replaces it*/
void SF2InstMod(SF2File* sf, int src, int dest, int amount, int amtSrc, int trans);
int SF2InstZoneCount(const SF2File* sf, int inst);	/*zones in an instrument so far*/
void SF2DropInstrument(SF2File* sf);				/*remove the last instrument (e.g. no zones)*/

/*Presets: one zone pointing to one instrument*/
void SF2AddPreset(SF2File* sf, const char* name, int program, int bank, int inst);

/*Write the file; returns 1 on success*/
int SF2Write(SF2File* sf, const char* path);

#endif
