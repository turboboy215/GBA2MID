/*A small ARM7TDMI interpreter (ARM and Thumb).

  It runs a game's own routines when GBA2MID needs exactly what the game computes, for instance a
  decoder too large to port by hand. It models the instruction sets of the ARM7TDMI (ARMv4T) and
  the GBA's memory: the ROM (read only) at 0x08000000 and its mirrors, the work memories at
  0x02000000 (256 KB) and 0x03000000 (32 KB). Everything else reads as 0 and ignores writes: there
  are no I/O registers, interrupts, BIOS calls (SWI), coprocessors or timing. The CPU stays in one
  mode, so MRS/MSR only see the condition flags.

  Unaligned loads rotate the word, as on the ARM7TDMI (LDRH: by 8; LDRSH: the byte, sign-extended).
  A routine is called with lr set to a return address outside the memory map; it ends when it
  branches there.*/
#include "pch.h"
#include <string.h>
#include "ARMCPU.h"

#define RETURN_ADDR	0xFFFFFFF0u

static uint32_t Ror(uint32_t v, unsigned s)
{
	s &= 31;
	return s ? (v >> s) | (v << (32 - s)) : v;
}

static unsigned char* Ptr(ArmCpu* cpu, uint32_t addr, int write)
{
	switch (addr >> 24)
	{
	case 0x02:
		return &cpu->ewram[addr & (ARM_EWRAM_SIZE - 1)];
	case 0x03:
		return &cpu->iwram[addr & (ARM_IWRAM_SIZE - 1)];
	case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D:
		if (write || (addr & 0x1FFFFFF) >= cpu->romSize)
			return NULL;
		return (unsigned char*)&cpu->rom[addr & 0x1FFFFFF];
	default:
		return NULL;
	}
}

uint32_t ArmRead8(ArmCpu* cpu, uint32_t addr)
{
	unsigned char* p = Ptr(cpu, addr, 0);
	return p ? p[0] : 0;
}

uint32_t ArmRead16(ArmCpu* cpu, uint32_t addr)
{
	addr &= ~1u;
	return ArmRead8(cpu, addr) | (ArmRead8(cpu, addr + 1) << 8);
}

uint32_t ArmRead32(ArmCpu* cpu, uint32_t addr)
{
	addr &= ~3u;
	return ArmRead16(cpu, addr) | (ArmRead16(cpu, addr + 2) << 16);
}

void ArmWrite8(ArmCpu* cpu, uint32_t addr, uint32_t value)
{
	unsigned char* p = Ptr(cpu, addr, 1);
	if (p)
		*p = (unsigned char)value;
}

void ArmWrite16(ArmCpu* cpu, uint32_t addr, uint32_t value)
{
	addr &= ~1u;
	ArmWrite8(cpu, addr, value);
	ArmWrite8(cpu, addr + 1, value >> 8);
}

void ArmWrite32(ArmCpu* cpu, uint32_t addr, uint32_t value)
{
	addr &= ~3u;
	ArmWrite16(cpu, addr, value);
	ArmWrite16(cpu, addr + 2, value >> 16);
}

/*Loads as the ARM7TDMI does them, unaligned addresses included*/
static uint32_t LoadWord(ArmCpu* cpu, uint32_t addr)
{
	return Ror(ArmRead32(cpu, addr), (addr & 3) * 8);
}

static uint32_t LoadHalf(ArmCpu* cpu, uint32_t addr)
{
	return Ror(ArmRead16(cpu, addr), (addr & 1) * 8);
}

static uint32_t LoadSignedHalf(ArmCpu* cpu, uint32_t addr)
{
	if (addr & 1)
		return (uint32_t)(int32_t)(int8_t)ArmRead8(cpu, addr);
	return (uint32_t)(int32_t)(int16_t)ArmRead16(cpu, addr);
}

void ArmInit(ArmCpu* cpu, const unsigned char* rom, unsigned long romSize)
{
	memset(cpu, 0, sizeof(*cpu));
	cpu->rom = rom;
	cpu->romSize = romSize;
}

static void SetNZ(ArmCpu* cpu, uint32_t v)
{
	cpu->n = (v >> 31) & 1;
	cpu->z = v == 0;
}

static uint32_t Add(ArmCpu* cpu, uint32_t a, uint32_t b, uint32_t carry, int s)
{
	uint64_t r = (uint64_t)a + b + carry;
	uint32_t v = (uint32_t)r;
	if (s)
	{
		SetNZ(cpu, v);
		cpu->c = (int)(r >> 32);
		cpu->v = (int)((~(a ^ b) & (a ^ v)) >> 31);
	}
	return v;
}

/*a - b - (1 - carry)*/
static uint32_t Sub(ArmCpu* cpu, uint32_t a, uint32_t b, uint32_t carry, int s)
{
	return Add(cpu, a, ~b, carry, s);
}

static int CondOk(ArmCpu* cpu, unsigned cond)
{
	switch (cond)
	{
	case 0x0: return cpu->z;
	case 0x1: return !cpu->z;
	case 0x2: return cpu->c;
	case 0x3: return !cpu->c;
	case 0x4: return cpu->n;
	case 0x5: return !cpu->n;
	case 0x6: return cpu->v;
	case 0x7: return !cpu->v;
	case 0x8: return cpu->c && !cpu->z;
	case 0x9: return !cpu->c || cpu->z;
	case 0xA: return cpu->n == cpu->v;
	case 0xB: return cpu->n != cpu->v;
	case 0xC: return !cpu->z && cpu->n == cpu->v;
	case 0xD: return cpu->z || cpu->n != cpu->v;
	case 0xE: return 1;
	default: return 0;
	}
}

/*The barrel shifter. imm: the amount is an immediate (0 has its special meanings).*/
static uint32_t Shift(ArmCpu* cpu, uint32_t v, unsigned type, unsigned amount, int imm, int* carry)
{
	if (!imm && amount == 0)
		return v;
	switch (type)
	{
	case 0:		/*LSL*/
		if (amount == 0)
			return v;
		if (amount < 32)
		{
			*carry = (v >> (32 - amount)) & 1;
			return v << amount;
		}
		*carry = amount == 32 ? (int)(v & 1) : 0;
		return 0;
	case 1:		/*LSR*/
		if (imm && amount == 0)
			amount = 32;
		if (amount < 32)
		{
			*carry = (v >> (amount - 1)) & 1;
			return v >> amount;
		}
		*carry = amount == 32 ? (int)(v >> 31) : 0;
		return 0;
	case 2:		/*ASR*/
		if (imm && amount == 0)
			amount = 32;
		if (amount < 32)
		{
			*carry = (v >> (amount - 1)) & 1;
			return (uint32_t)((int32_t)v >> amount);
		}
		*carry = (int)(v >> 31);
		return (v >> 31) ? 0xFFFFFFFFu : 0;
	default:	/*ROR; RRX for an immediate 0*/
		if (imm && amount == 0)
		{
			int c = *carry;
			*carry = (int)(v & 1);
			return (v >> 1) | ((uint32_t)c << 31);
		}
		amount &= 31;
		if (amount == 0)
		{
			*carry = (int)(v >> 31);
			return v;
		}
		*carry = (v >> (amount - 1)) & 1;
		return Ror(v, amount);
	}
}

/*The data processing operations (shared by ARM and Thumb). Returns 1 if Rd was written.*/
static void DataOp(ArmCpu* cpu, unsigned op, unsigned rd, uint32_t a, uint32_t b, int s, int shiftCarry)
{
	uint32_t res = 0;
	int write = 1, logical = 0;

	switch (op)
	{
	case 0x0: res = a & b; logical = 1; break;
	case 0x1: res = a ^ b; logical = 1; break;
	case 0x2: res = Sub(cpu, a, b, 1, s); break;
	case 0x3: res = Sub(cpu, b, a, 1, s); break;
	case 0x4: res = Add(cpu, a, b, 0, s); break;
	case 0x5: res = Add(cpu, a, b, (uint32_t)cpu->c, s); break;
	case 0x6: res = Sub(cpu, a, b, (uint32_t)cpu->c, s); break;
	case 0x7: res = Sub(cpu, b, a, (uint32_t)cpu->c, s); break;
	case 0x8: res = a & b; logical = 1; write = 0; break;
	case 0x9: res = a ^ b; logical = 1; write = 0; break;
	case 0xA: Sub(cpu, a, b, 1, 1); write = 0; break;
	case 0xB: Add(cpu, a, b, 0, 1); write = 0; break;
	case 0xC: res = a | b; logical = 1; break;
	case 0xD: res = b; logical = 1; break;
	case 0xE: res = a & ~b; logical = 1; break;
	default: res = ~b; logical = 1; break;
	}
	if (s && logical)
	{
		SetNZ(cpu, res);
		cpu->c = shiftCarry;
	}
	if (write)
		cpu->r[rd] = res;
}

/*Reads a register as an instruction sees it (pc: the instruction + 8, or + 4 in Thumb)*/
static uint32_t Reg(ArmCpu* cpu, unsigned i, uint32_t pc)
{
	return i == 15 ? pc + (cpu->thumb ? 4 : 8) : cpu->r[i];
}

static void Branch(ArmCpu* cpu, uint32_t target)
{
	cpu->r[15] = target & (cpu->thumb ? ~1u : ~3u);
}

static void BranchExchange(ArmCpu* cpu, uint32_t target)
{
	cpu->thumb = (int)(target & 1);
	Branch(cpu, target);
}

/*One ARM instruction; returns 0, or -1 for one it cannot run*/
static int StepArm(ArmCpu* cpu)
{
	uint32_t pc = cpu->r[15], i = ArmRead32(cpu, pc);
	unsigned cond = i >> 28;

	cpu->r[15] = pc + 4;
	if (!CondOk(cpu, cond))
		return cond == 0xF ? -1 : 0;

	switch ((i >> 25) & 7)
	{
	case 0:
	case 1:
		if ((i & 0x0FFFFFF0) == 0x012FFF10)		/*BX*/
		{
			BranchExchange(cpu, Reg(cpu, i & 15, pc));
			return 0;
		}
		if (((i >> 25) & 7) == 0 && (i & 0x90) == 0x90)
		{
			unsigned rn = (i >> 16) & 15, rd = (i >> 12) & 15, rs = (i >> 8) & 15, rm = i & 15;
			if ((i & 0x0FC000F0) == 0x00000090)		/*MUL, MLA*/
			{
				uint32_t res = cpu->r[rm] * cpu->r[rs] + ((i >> 21) & 1 ? cpu->r[rd] : 0);
				cpu->r[rn] = res;
				if (i & (1u << 20))
					SetNZ(cpu, res);
				return 0;
			}
			if ((i & 0x0F8000F0) == 0x00800090)		/*UMULL, UMLAL, SMULL, SMLAL*/
			{
				uint64_t res;
				if (i & (1u << 22))
					res = (uint64_t)((int64_t)(int32_t)cpu->r[rm] * (int32_t)cpu->r[rs]);
				else
					res = (uint64_t)cpu->r[rm] * cpu->r[rs];
				if (i & (1u << 21))
					res += ((uint64_t)cpu->r[rn] << 32) | cpu->r[rd];
				cpu->r[rd] = (uint32_t)res;
				cpu->r[rn] = (uint32_t)(res >> 32);
				if (i & (1u << 20))
				{
					cpu->n = (int)(res >> 63);
					cpu->z = res == 0;
				}
				return 0;
			}
			if ((i & 0x0FB00FF0) == 0x01000090)		/*SWP, SWPB*/
			{
				uint32_t addr = cpu->r[rn], old;
				if (i & (1u << 22))
				{
					old = ArmRead8(cpu, addr);
					ArmWrite8(cpu, addr, cpu->r[rm]);
				}
				else
				{
					old = LoadWord(cpu, addr);
					ArmWrite32(cpu, addr, cpu->r[rm]);
				}
				cpu->r[rd] = old;
				return 0;
			}
			if (i & 0x60)		/*LDRH, STRH, LDRSB, LDRSH*/
			{
				int p = (i >> 24) & 1, u = (i >> 23) & 1, w = (i >> 21) & 1, l = (i >> 20) & 1;
				uint32_t off = (i & (1u << 22)) ? (((i >> 4) & 0xF0) | (i & 15)) : cpu->r[rm];
				uint32_t base = Reg(cpu, rn, pc), addr = p ? (u ? base + off : base - off) : base;
				unsigned sh = (i >> 5) & 3;
				if (l)
				{
					uint32_t v = sh == 1 ? LoadHalf(cpu, addr) : sh == 2 ? (uint32_t)(int32_t)(int8_t)ArmRead8(cpu, addr) : LoadSignedHalf(cpu, addr);
					if (!p || w)
						cpu->r[rn] = u ? base + off : base - off;
					if (rd == 15)
						Branch(cpu, v);
					else
						cpu->r[rd] = v;
				}
				else
				{
					ArmWrite16(cpu, addr, Reg(cpu, rd, pc) + (rd == 15 ? 4 : 0));
					if (!p || w)
						cpu->r[rn] = u ? base + off : base - off;
				}
				return 0;
			}
			return -1;
		}
		if ((i & 0x0FBF0FFF) == 0x010F0000)		/*MRS*/
		{
			cpu->r[(i >> 12) & 15] = ((uint32_t)cpu->n << 31) | ((uint32_t)cpu->z << 30) | ((uint32_t)cpu->c << 29) | ((uint32_t)cpu->v << 28) | ((uint32_t)cpu->thumb << 5) | 0x1F;
			return 0;
		}
		if ((i & 0x0DB0F000) == 0x0120F000)		/*MSR: only the flags*/
		{
			uint32_t v = (i & (1u << 25)) ? Ror(i & 0xFF, ((i >> 8) & 15) * 2) : cpu->r[i & 15];
			if (i & (1u << 19))
			{
				cpu->n = (v >> 31) & 1;
				cpu->z = (v >> 30) & 1;
				cpu->c = (v >> 29) & 1;
				cpu->v = (v >> 28) & 1;
			}
			return 0;
		}
		{
			unsigned op = (i >> 21) & 15, rn = (i >> 16) & 15, rd = (i >> 12) & 15;
			int s = (i >> 20) & 1, carry = cpu->c;
			uint32_t b, a;
			if (i & (1u << 25))
			{
				unsigned rot = ((i >> 8) & 15) * 2;
				b = Ror(i & 0xFF, rot);
				if (rot)
					carry = (int)(b >> 31);
			}
			else if (i & 0x10)
			{
				unsigned amount = cpu->r[(i >> 8) & 15] & 0xFF;
				uint32_t m = (i & 15) == 15 ? pc + 12 : cpu->r[i & 15];
				b = Shift(cpu, m, (i >> 5) & 3, amount, 0, &carry);
			}
			else
				b = Shift(cpu, Reg(cpu, i & 15, pc), (i >> 5) & 3, (i >> 7) & 31, 1, &carry);
			a = (i & 0x10) && !(i & (1u << 25)) && rn == 15 ? pc + 12 : Reg(cpu, rn, pc);
			DataOp(cpu, op, rd, a, b, s, carry);
			if (rd == 15 && (op < 8 || op > 11))
				Branch(cpu, cpu->r[15]);
			return 0;
		}

	case 2:
	case 3:		/*LDR, STR, LDRB, STRB*/
	{
		int p = (i >> 24) & 1, u = (i >> 23) & 1, bt = (i >> 22) & 1, w = (i >> 21) & 1, l = (i >> 20) & 1;
		unsigned rn = (i >> 16) & 15, rd = (i >> 12) & 15;
		uint32_t off, base, addr;
		if (i & (1u << 25))
		{
			int carry = cpu->c;
			if (i & 0x10)
				return -1;
			off = Shift(cpu, cpu->r[i & 15], (i >> 5) & 3, (i >> 7) & 31, 1, &carry);
		}
		else
			off = i & 0xFFF;
		base = Reg(cpu, rn, pc);
		addr = p ? (u ? base + off : base - off) : base;
		if (l)
		{
			uint32_t v = bt ? ArmRead8(cpu, addr) : LoadWord(cpu, addr);
			if (!p || w)
				cpu->r[rn] = u ? base + off : base - off;
			if (rd == 15)
				Branch(cpu, v);
			else
				cpu->r[rd] = v;
		}
		else
		{
			uint32_t v = Reg(cpu, rd, pc) + (rd == 15 ? 4 : 0);
			if (bt)
				ArmWrite8(cpu, addr, v);
			else
				ArmWrite32(cpu, addr, v);
			if (!p || w)
				cpu->r[rn] = u ? base + off : base - off;
		}
		return 0;
	}

	case 4:		/*LDM, STM*/
	{
		int p = (i >> 24) & 1, u = (i >> 23) & 1, w = (i >> 21) & 1, l = (i >> 20) & 1;
		unsigned rn = (i >> 16) & 15, list = i & 0xFFFF, count = 0, k;
		uint32_t base = cpu->r[rn], addr, end;
		for (k = 0; k < 16; k++)
			count += (list >> k) & 1;
		if (count == 0)
			return 0;
		if (u)
		{
			addr = base + (p ? 4 : 0);
			end = base + 4 * count;
		}
		else
		{
			addr = base - 4 * count + (p ? 0 : 4);
			end = base - 4 * count;
		}
		if (l)
		{
			uint32_t pcValue = 0;
			int loadPc = 0;
			if (w)
				cpu->r[rn] = end;
			for (k = 0; k < 16; k++)
			{
				if (!((list >> k) & 1))
					continue;
				if (k == 15)
				{
					pcValue = ArmRead32(cpu, addr);
					loadPc = 1;
				}
				else
					cpu->r[k] = ArmRead32(cpu, addr);
				addr += 4;
			}
			if (loadPc)
				Branch(cpu, pcValue);
		}
		else
		{
			for (k = 0; k < 16; k++)
			{
				if (!((list >> k) & 1))
					continue;
				ArmWrite32(cpu, addr, k == 15 ? pc + 12 : cpu->r[k]);
				addr += 4;
			}
			if (w)
				cpu->r[rn] = end;
		}
		return 0;
	}

	case 5:		/*B, BL*/
	{
		int32_t off = (int32_t)(i << 8) >> 6;
		if (i & (1u << 24))
			cpu->r[14] = pc + 4;
		Branch(cpu, pc + 8 + (uint32_t)off);
		return 0;
	}

	default:	/*coprocessors, SWI*/
		return -1;
	}
}

/*One Thumb instruction; returns 0, or -1 for one it cannot run*/
static int StepThumb(ArmCpu* cpu)
{
	uint32_t pc = cpu->r[15], i = ArmRead16(cpu, pc);
	unsigned rd = i & 7, rs = (i >> 3) & 7;

	cpu->r[15] = pc + 2;
	switch (i >> 13)
	{
	case 0:
		if (((i >> 11) & 3) != 3)		/*LSL, LSR, ASR #imm*/
		{
			int carry = cpu->c;
			uint32_t v = Shift(cpu, cpu->r[rs], (i >> 11) & 3, (i >> 6) & 31, 1, &carry);
			cpu->r[rd] = v;
			SetNZ(cpu, v);
			cpu->c = carry;
		}
		else		/*ADD, SUB: register or 3-bit immediate*/
		{
			uint32_t b = (i & (1u << 10)) ? (i >> 6) & 7 : cpu->r[(i >> 6) & 7];
			cpu->r[rd] = (i & (1u << 9)) ? Sub(cpu, cpu->r[rs], b, 1, 1) : Add(cpu, cpu->r[rs], b, 0, 1);
		}
		return 0;

	case 1:		/*MOV, CMP, ADD, SUB #imm8*/
	{
		unsigned r = (i >> 8) & 7;
		uint32_t imm = i & 0xFF;
		switch ((i >> 11) & 3)
		{
		case 0: cpu->r[r] = imm; SetNZ(cpu, imm); break;
		case 1: Sub(cpu, cpu->r[r], imm, 1, 1); break;
		case 2: cpu->r[r] = Add(cpu, cpu->r[r], imm, 0, 1); break;
		default: cpu->r[r] = Sub(cpu, cpu->r[r], imm, 1, 1); break;
		}
		return 0;
	}

	case 2:
		if ((i >> 10) == 0x10)		/*ALU operations*/
		{
			unsigned op = (i >> 6) & 15;
			uint32_t a = cpu->r[rd], b = cpu->r[rs];
			int carry = cpu->c;
			switch (op)
			{
			case 0x0: DataOp(cpu, 0x0, rd, a, b, 1, carry); break;		/*AND*/
			case 0x1: DataOp(cpu, 0x1, rd, a, b, 1, carry); break;		/*EOR*/
			case 0x2: case 0x3: case 0x4: case 0x7:					/*LSL, LSR, ASR, ROR by register*/
			{
				static const unsigned type[8] = { 0, 0, 0, 1, 2, 0, 0, 3 };
				uint32_t v = Shift(cpu, a, type[op], b & 0xFF, 0, &carry);
				cpu->r[rd] = v;
				SetNZ(cpu, v);
				cpu->c = carry;
				break;
			}
			case 0x5: cpu->r[rd] = Add(cpu, a, b, (uint32_t)cpu->c, 1); break;		/*ADC*/
			case 0x6: cpu->r[rd] = Sub(cpu, a, b, (uint32_t)cpu->c, 1); break;		/*SBC*/
			case 0x8: DataOp(cpu, 0x8, rd, a, b, 1, carry); break;		/*TST*/
			case 0x9: cpu->r[rd] = Sub(cpu, 0, b, 1, 1); break;			/*NEG*/
			case 0xA: Sub(cpu, a, b, 1, 1); break;						/*CMP*/
			case 0xB: Add(cpu, a, b, 0, 1); break;						/*CMN*/
			case 0xC: DataOp(cpu, 0xC, rd, a, b, 1, carry); break;		/*ORR*/
			case 0xD: cpu->r[rd] = a * b; SetNZ(cpu, cpu->r[rd]); break;	/*MUL*/
			case 0xE: DataOp(cpu, 0xE, rd, a, b, 1, carry); break;		/*BIC*/
			default: DataOp(cpu, 0xF, rd, a, b, 1, carry); break;		/*MVN*/
			}
			return 0;
		}
		if ((i >> 10) == 0x11)		/*high registers: ADD, CMP, MOV, BX*/
		{
			unsigned d = rd | ((i >> 4) & 8), m = (i >> 3) & 15;
			uint32_t b = Reg(cpu, m, pc);
			switch ((i >> 8) & 3)
			{
			case 0:
				cpu->r[d] = Reg(cpu, d, pc) + b;
				if (d == 15)
					Branch(cpu, cpu->r[15]);
				break;
			case 1:
				Sub(cpu, Reg(cpu, d, pc), b, 1, 1);
				break;
			case 2:
				cpu->r[d] = b;
				if (d == 15)
					Branch(cpu, b);
				break;
			default:
				BranchExchange(cpu, b);
				break;
			}
			return 0;
		}
		if ((i >> 11) == 0x09)		/*LDR pc-relative*/
		{
			cpu->r[(i >> 8) & 7] = ArmRead32(cpu, ((pc + 4) & ~3u) + (i & 0xFF) * 4);
			return 0;
		}
		{		/*load/store with a register offset*/
			uint32_t addr = cpu->r[rs] + cpu->r[(i >> 6) & 7];
			switch ((i >> 9) & 7)
			{
			case 0: ArmWrite32(cpu, addr, cpu->r[rd]); break;
			case 1: ArmWrite16(cpu, addr, cpu->r[rd]); break;
			case 2: ArmWrite8(cpu, addr, cpu->r[rd]); break;
			case 3: cpu->r[rd] = (uint32_t)(int32_t)(int8_t)ArmRead8(cpu, addr); break;
			case 4: cpu->r[rd] = LoadWord(cpu, addr); break;
			case 5: cpu->r[rd] = LoadHalf(cpu, addr); break;
			case 6: cpu->r[rd] = ArmRead8(cpu, addr); break;
			default: cpu->r[rd] = LoadSignedHalf(cpu, addr); break;
			}
			return 0;
		}

	case 3:		/*load/store with an immediate offset*/
	{
		uint32_t off = (i >> 6) & 31;
		int byte = (i >> 12) & 1, load = (i >> 11) & 1;
		uint32_t addr = cpu->r[rs] + (byte ? off : off * 4);
		if (load)
			cpu->r[rd] = byte ? ArmRead8(cpu, addr) : LoadWord(cpu, addr);
		else if (byte)
			ArmWrite8(cpu, addr, cpu->r[rd]);
		else
			ArmWrite32(cpu, addr, cpu->r[rd]);
		return 0;
	}

	case 4:
		if (!(i & (1u << 12)))		/*LDRH, STRH #imm*/
		{
			uint32_t addr = cpu->r[rs] + ((i >> 6) & 31) * 2;
			if (i & (1u << 11))
				cpu->r[rd] = LoadHalf(cpu, addr);
			else
				ArmWrite16(cpu, addr, cpu->r[rd]);
		}
		else		/*sp-relative LDR, STR*/
		{
			uint32_t addr = cpu->r[13] + (i & 0xFF) * 4;
			unsigned r = (i >> 8) & 7;
			if (i & (1u << 11))
				cpu->r[r] = LoadWord(cpu, addr);
			else
				ArmWrite32(cpu, addr, cpu->r[r]);
		}
		return 0;

	case 5:
		if (!(i & (1u << 12)))		/*ADD Rd, pc/sp, #imm*/
		{
			uint32_t base = (i & (1u << 11)) ? cpu->r[13] : (pc + 4) & ~3u;
			cpu->r[(i >> 8) & 7] = base + (i & 0xFF) * 4;
			return 0;
		}
		if ((i & 0x0F00) == 0x0000)		/*ADD sp, #+/-imm*/
		{
			uint32_t off = (i & 0x7F) * 4;
			cpu->r[13] = (i & 0x80) ? cpu->r[13] - off : cpu->r[13] + off;
			return 0;
		}
		if ((i & 0x0600) == 0x0400)		/*PUSH, POP*/
		{
			unsigned list = i & 0xFF, k, count = 0;
			int extra = (i >> 8) & 1;
			for (k = 0; k < 8; k++)
				count += (list >> k) & 1;
			if (!(i & (1u << 11)))
			{
				uint32_t addr = cpu->r[13] - 4 * (count + extra);
				cpu->r[13] = addr;
				for (k = 0; k < 8; k++)
					if ((list >> k) & 1)
					{
						ArmWrite32(cpu, addr, cpu->r[k]);
						addr += 4;
					}
				if (extra)
					ArmWrite32(cpu, addr, cpu->r[14]);
			}
			else
			{
				uint32_t addr = cpu->r[13];
				for (k = 0; k < 8; k++)
					if ((list >> k) & 1)
					{
						cpu->r[k] = ArmRead32(cpu, addr);
						addr += 4;
					}
				if (extra)
				{
					Branch(cpu, ArmRead32(cpu, addr));
					addr += 4;
				}
				cpu->r[13] = addr;
			}
			return 0;
		}
		return -1;

	case 6:
		if (!(i & (1u << 12)))		/*LDMIA, STMIA*/
		{
			unsigned r = (i >> 8) & 7, list = i & 0xFF, k;
			uint32_t addr = cpu->r[r];
			if (list == 0)
				return 0;
			for (k = 0; k < 8; k++)
				if ((list >> k) & 1)
				{
					if (i & (1u << 11))
						cpu->r[k] = ArmRead32(cpu, addr);
					else
						ArmWrite32(cpu, addr, cpu->r[k]);
					addr += 4;
				}
			if (!(i & (1u << 11)) || !((list >> r) & 1))
				cpu->r[r] = addr;
			return 0;
		}
		if (((i >> 8) & 15) >= 0xE)		/*SWI, or undefined*/
			return -1;
		if (CondOk(cpu, (i >> 8) & 15))		/*conditional branch*/
			Branch(cpu, pc + 4 + (uint32_t)((int32_t)(int8_t)(i & 0xFF) * 2));
		return 0;

	default:
		if ((i >> 11) == 0x1C)		/*B*/
		{
			int32_t off = (int32_t)(i << 21) >> 20;
			Branch(cpu, pc + 4 + (uint32_t)off);
			return 0;
		}
		if ((i >> 11) == 0x1E)		/*BL, first half*/
		{
			int32_t off = (int32_t)(i << 21) >> 9;
			cpu->r[14] = pc + 4 + (uint32_t)off;
			return 0;
		}
		if ((i >> 11) == 0x1F)		/*BL, second half*/
		{
			uint32_t target = cpu->r[14] + (i & 0x7FF) * 2;
			cpu->r[14] = (pc + 2) | 1;
			Branch(cpu, target);
			return 0;
		}
		return -1;
	}
}

int ArmCall(ArmCpu* cpu, uint32_t addr, const uint32_t* args, int numArgs, unsigned long long maxSteps)
{
	int k;
	unsigned long long n;

	for (k = 0; k < numArgs && k < 4; k++)
		cpu->r[k] = args[k];
	if (cpu->r[13] == 0)
		cpu->r[13] = 0x03007F00;
	cpu->r[14] = RETURN_ADDR | (addr & 1);
	BranchExchange(cpu, addr);
	cpu->badPc = 0;
	for (n = 0; n < maxSteps; n++)
	{
		if ((cpu->r[15] & ~3u) == RETURN_ADDR)
			return 0;
		if ((cpu->thumb ? StepThumb(cpu) : StepArm(cpu)) < 0)
		{
			cpu->badPc = cpu->r[15] - (cpu->thumb ? 2 : 4);
			return -1;
		}
		cpu->steps++;
	}
	return -1;
}
