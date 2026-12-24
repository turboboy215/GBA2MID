/*A small ARM7TDMI interpreter (ARM and Thumb) for running a game's own decoder routines*/
#ifndef ARMCPU_H
#define ARMCPU_H

#include <stdint.h>

#define ARM_EWRAM_SIZE	0x40000
#define ARM_IWRAM_SIZE	0x8000

typedef struct
{
	uint32_t r[16];
	int n, z, c, v;			/*condition flags*/
	int thumb;				/*1: Thumb state*/
	const unsigned char* rom;
	unsigned long romSize;
	unsigned char ewram[ARM_EWRAM_SIZE];
	unsigned char iwram[ARM_IWRAM_SIZE];
	unsigned long long steps;
	uint32_t badPc;			/*where an unsupported instruction was met (0 if none)*/
} ArmCpu;

/*Clears the registers and the work memory; the ROM is mapped at 0x08000000 (and its mirrors)*/
void ArmInit(ArmCpu* cpu, const unsigned char* rom, unsigned long romSize);

/*Calls the routine at addr (bit 0 set: Thumb) with up to four arguments in r0-r3, until it returns or
  maxSteps instructions have run. Returns 0 when it returned, -1 otherwise. r0 holds the return value.*/
int ArmCall(ArmCpu* cpu, uint32_t addr, const uint32_t* args, int numArgs, unsigned long long maxSteps);

uint32_t ArmRead32(ArmCpu* cpu, uint32_t addr);
uint32_t ArmRead16(ArmCpu* cpu, uint32_t addr);
uint32_t ArmRead8(ArmCpu* cpu, uint32_t addr);
void ArmWrite32(ArmCpu* cpu, uint32_t addr, uint32_t value);
void ArmWrite16(ArmCpu* cpu, uint32_t addr, uint32_t value);
void ArmWrite8(ArmCpu* cpu, uint32_t addr, uint32_t value);

#endif
