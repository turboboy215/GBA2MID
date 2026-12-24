/*SoundFont 2.01 (.sf2) writer*/
#include "pch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "SF2.h"
#include "Shared.h"

typedef struct { uint16_t oper; uint16_t amount; } Gen;
typedef struct { uint16_t genNdx, modNdx; } Bag;
typedef struct { uint16_t src, dest; int16_t amount; uint16_t amtSrc, trans; } Mod;
typedef struct { char name[20]; uint16_t bagNdx; } Inst;
typedef struct { char name[20]; uint16_t program, bank, bagNdx; } Preset;
typedef struct
{
	char name[20];
	uint32_t start, end, loopStart, loopEnd, rate;
	uint8_t root;
	int8_t correction;
} SampleHdr;

struct SF2File
{
	char name[256];
	int16_t* data; size_t dataLen, dataCap;
	SampleHdr* smp; size_t numSmp, capSmp;
	Inst* inst; size_t numInst, capInst;
	Bag* ibag; size_t numIbag, capIbag;
	Gen* igen; size_t numIgen, capIgen;
	Mod* imod; size_t numImod, capImod;
	Preset* pre; size_t numPre, capPre;
	Bag* pbag; size_t numPbag, capPbag;
	Gen* pgen; size_t numPgen, capPgen;
};

/*Grow an array to hold one more element*/
static int Grow(void** arr, size_t* cap, size_t count, size_t size)
{
	void* p;
	size_t newCap;

	if (count < *cap)
		return 1;
	newCap = *cap ? *cap * 2 : 64;
	while (newCap <= count)
		newCap *= 2;
	p = realloc(*arr, newCap * size);
	if (p == NULL)
		return 0;
	*arr = p;
	*cap = newCap;
	return 1;
}
#define GROW(arr, n, cap) Grow((void**)&(arr), &(cap), (n), sizeof(*(arr)))

static void CopyName(char dest[20], const char* src)
{
	memset(dest, 0, 20);
	strncpy(dest, src, 19);
}

SF2File* SF2New(const char* name)
{
	SF2File* sf = (SF2File*)calloc(1, sizeof(SF2File));
	if (sf != NULL)
		snprintf(sf->name, sizeof(sf->name), "%s", name);
	return sf;
}

void SF2Free(SF2File* sf)
{
	if (sf == NULL)
		return;
	free(sf->data); free(sf->smp); free(sf->inst); free(sf->ibag); free(sf->igen); free(sf->imod);
	free(sf->pre); free(sf->pbag); free(sf->pgen);
	free(sf);
}

int SF2AddSample(SF2File* sf, const char* name, const int16_t* data, uint32_t length, uint32_t rate,
	int rootKey, int correction, uint32_t loopStart, uint32_t loopEnd)
{
	SampleHdr* h;
	uint32_t stored = length < 48 ? 48 : length;	/*the spec's minimum: shorter samples are padded with silence (FluidSynth rejects them and can crash)*/
	size_t need = sf->dataLen + stored + 46;

	if (length == 0 || !GROW(sf->smp, sf->numSmp, sf->capSmp))
		return -1;
	if (need > sf->dataCap)
	{
		size_t cap = sf->dataCap ? sf->dataCap : 65536;
		int16_t* p;
		while (cap < need)
			cap *= 2;
		p = (int16_t*)realloc(sf->data, cap * sizeof(int16_t));
		if (p == NULL)
			return -1;
		sf->data = p;
		sf->dataCap = cap;
	}

	h = &sf->smp[sf->numSmp];
	CopyName(h->name, name);
	h->start = (uint32_t)sf->dataLen;
	h->end = h->start + stored;
	if (loopEnd > length)
		loopEnd = length;
	if (loopStart >= loopEnd)
		loopStart = 0;
	h->loopStart = h->start + loopStart;
	h->loopEnd = h->start + loopEnd;
	h->rate = rate;
	h->root = (uint8_t)(rootKey < 0 ? 0 : rootKey > 127 ? 127 : rootKey);
	h->correction = (int8_t)(correction < -99 ? -99 : correction > 99 ? 99 : correction);

	memcpy(&sf->data[sf->dataLen], data, length * sizeof(int16_t));
	memset(&sf->data[sf->dataLen + length], 0, (stored - length + 46) * sizeof(int16_t));	/*46 zero points after each sample*/
	sf->dataLen = need;
	return (int)sf->numSmp++;
}

int SF2NewInstrument(SF2File* sf, const char* name)
{
	if (!GROW(sf->inst, sf->numInst, sf->capInst))
		return -1;
	CopyName(sf->inst[sf->numInst].name, name);
	sf->inst[sf->numInst].bagNdx = (uint16_t)sf->numIbag;
	return (int)sf->numInst++;
}

void SF2NewInstZone(SF2File* sf)
{
	if (!GROW(sf->ibag, sf->numIbag, sf->capIbag))
		return;
	sf->ibag[sf->numIbag].genNdx = (uint16_t)sf->numIgen;
	sf->ibag[sf->numIbag++].modNdx = (uint16_t)sf->numImod;
}

void SF2InstMod(SF2File* sf, int src, int dest, int amount, int amtSrc, int trans)
{
	if (amount < -32768)
		amount = -32768;
	if (amount > 32767)
		amount = 32767;
	if (!GROW(sf->imod, sf->numImod, sf->capImod))
		return;
	sf->imod[sf->numImod].src = (uint16_t)src;
	sf->imod[sf->numImod].dest = (uint16_t)dest;
	sf->imod[sf->numImod].amount = (int16_t)amount;
	sf->imod[sf->numImod].amtSrc = (uint16_t)amtSrc;
	sf->imod[sf->numImod].trans = (uint16_t)trans;
	sf->numImod++;
}

void SF2InstGen(SF2File* sf, int oper, int amount)
{
	if (amount < -32768)
		amount = -32768;
	if (amount > 32767)
		amount = 32767;
	if (!GROW(sf->igen, sf->numIgen, sf->capIgen))
		return;
	sf->igen[sf->numIgen].oper = (uint16_t)oper;
	sf->igen[sf->numIgen].amount = (uint16_t)(int16_t)amount;
	sf->numIgen++;
}

void SF2InstGenRange(SF2File* sf, int oper, int lo, int hi)
{
	if (!GROW(sf->igen, sf->numIgen, sf->capIgen))
		return;
	sf->igen[sf->numIgen].oper = (uint16_t)oper;
	sf->igen[sf->numIgen].amount = (uint16_t)((lo & 0xFF) | ((hi & 0xFF) << 8));
	sf->numIgen++;
}

int SF2InstZoneCount(const SF2File* sf, int inst)
{
	size_t end = (size_t)inst + 1 < sf->numInst ? sf->inst[inst + 1].bagNdx : sf->numIbag;
	return (int)(end - sf->inst[inst].bagNdx);
}

void SF2DropInstrument(SF2File* sf)
{
	if (sf->numInst == 0)
		return;
	sf->numInst--;
	/*Drop its zones and their generators too*/
	if (sf->inst[sf->numInst].bagNdx < sf->numIbag)
	{
		sf->numIgen = sf->ibag[sf->inst[sf->numInst].bagNdx].genNdx;
		sf->numImod = sf->ibag[sf->inst[sf->numInst].bagNdx].modNdx;
	}
	sf->numIbag = sf->inst[sf->numInst].bagNdx;
}

void SF2AddPreset(SF2File* sf, const char* name, int program, int bank, int inst)
{
	if (!GROW(sf->pre, sf->numPre, sf->capPre) || !GROW(sf->pbag, sf->numPbag, sf->capPbag) ||
		!GROW(sf->pgen, sf->numPgen, sf->capPgen))
		return;
	CopyName(sf->pre[sf->numPre].name, name);
	sf->pre[sf->numPre].program = (uint16_t)program;
	sf->pre[sf->numPre].bank = (uint16_t)bank;
	sf->pre[sf->numPre].bagNdx = (uint16_t)sf->numPbag;
	sf->numPre++;
	sf->pbag[sf->numPbag++].genNdx = (uint16_t)sf->numPgen;
	sf->pgen[sf->numPgen].oper = SF2_GEN_INSTRUMENT;
	sf->pgen[sf->numPgen].amount = (uint16_t)inst;
	sf->numPgen++;
}

/* ------------------------------------------------------------------------- */
/* Writing                                                                   */
/* ------------------------------------------------------------------------- */

static void W8(FILE* f, unsigned v) { fputc((int)(v & 0xFF), f); }
static void W16(FILE* f, unsigned v) { W8(f, v); W8(f, v >> 8); }
static void W32(FILE* f, unsigned long v) { W16(f, (unsigned)(v & 0xFFFF)); W16(f, (unsigned)(v >> 16)); }
static void WID(FILE* f, const char* id) { fwrite(id, 1, 4, f); }
static void WName(FILE* f, const char* name) { fwrite(name, 1, 20, f); }

/*Zero-terminated, even-length INFO string chunk*/
static unsigned long InfoStrSize(const char* s) { unsigned long n = (unsigned long)strlen(s) + 1; return n + (n & 1); }
static void WInfoStr(FILE* f, const char* id, const char* s)
{
	unsigned long n = InfoStrSize(s);
	unsigned long i;
	WID(f, id);
	W32(f, n);
	fwrite(s, 1, strlen(s), f);
	for (i = (unsigned long)strlen(s); i < n; i++)
		W8(f, 0);
}

int SF2Write(SF2File* sf, const char* path)
{
	FILE* f;
	unsigned long infoSize, sdtaSize, pdtaSize;
	unsigned long phdrN = sf->numPre + 1, pbagN = sf->numPbag + 1, pgenN = sf->numPgen + 1;
	unsigned long instN = sf->numInst + 1, ibagN = sf->numIbag + 1, igenN = sf->numIgen + 1, imodN = sf->numImod + 1;
	unsigned long shdrN = sf->numSmp + 1;
	const char* isng = "EMU8000";
	const char* isft = "GBA2MID";
	size_t i;

	if (sf->numSmp == 0 || sf->numPre == 0)
		return 0;
	/*Record indexes are 16-bit*/
	if (sf->numIgen >= 65535 || sf->numIbag >= 65535 || sf->numPgen >= 65535 || sf->numPbag >= 65535 ||
		sf->numInst >= 65535 || sf->numSmp >= 65535 || sf->numImod >= 65535)
	{
		printf("ERROR: Too many SoundFont records (%u instrument zones, %u generators)!\n",
			(unsigned)sf->numIbag, (unsigned)sf->numIgen);
		return 0;
	}
	if ((f = OpenOutFile(path)) == NULL)
		return 0;

	infoSize = 4 + (8 + 4) + (8 + InfoStrSize(isng)) + (8 + InfoStrSize(sf->name)) + (8 + InfoStrSize(isft));
	sdtaSize = 4 + 8 + (unsigned long)sf->dataLen * 2;
	pdtaSize = 4 + 9 * 8 + phdrN * 38 + pbagN * 4 + 10 + pgenN * 4 +
		instN * 22 + ibagN * 4 + imodN * 10 + igenN * 4 + shdrN * 46;

	WID(f, "RIFF");
	W32(f, 4 + (8 + infoSize) + (8 + sdtaSize) + (8 + pdtaSize));
	WID(f, "sfbk");

	/*INFO*/
	WID(f, "LIST"); W32(f, infoSize); WID(f, "INFO");
	WID(f, "ifil"); W32(f, 4); W16(f, 2); W16(f, 1);
	WInfoStr(f, "isng", isng);
	WInfoStr(f, "INAM", sf->name);
	WInfoStr(f, "ISFT", isft);

	/*Sample data*/
	WID(f, "LIST"); W32(f, sdtaSize); WID(f, "sdta");
	WID(f, "smpl"); W32(f, (unsigned long)sf->dataLen * 2);
	for (i = 0; i < sf->dataLen; i++)
		W16(f, (uint16_t)sf->data[i]);

	/*Articulation*/
	WID(f, "LIST"); W32(f, pdtaSize); WID(f, "pdta");

	WID(f, "phdr"); W32(f, phdrN * 38);
	for (i = 0; i <= sf->numPre; i++)
	{
		char eop[20] = "EOP";
		const Preset* p = i < sf->numPre ? &sf->pre[i] : NULL;
		WName(f, p ? p->name : eop);
		W16(f, p ? p->program : 0);
		W16(f, p ? p->bank : 0);
		W16(f, p ? p->bagNdx : (unsigned)sf->numPbag);
		W32(f, 0); W32(f, 0); W32(f, 0);
	}
	WID(f, "pbag"); W32(f, pbagN * 4);
	for (i = 0; i <= sf->numPbag; i++)
	{
		W16(f, i < sf->numPbag ? sf->pbag[i].genNdx : (unsigned)sf->numPgen);
		W16(f, 0);
	}
	WID(f, "pmod"); W32(f, 10); W32(f, 0); W32(f, 0); W16(f, 0);
	WID(f, "pgen"); W32(f, pgenN * 4);
	for (i = 0; i <= sf->numPgen; i++)
	{
		W16(f, i < sf->numPgen ? sf->pgen[i].oper : 0);
		W16(f, i < sf->numPgen ? sf->pgen[i].amount : 0);
	}

	WID(f, "inst"); W32(f, instN * 22);
	for (i = 0; i <= sf->numInst; i++)
	{
		char eoi[20] = "EOI";
		WName(f, i < sf->numInst ? sf->inst[i].name : eoi);
		W16(f, i < sf->numInst ? sf->inst[i].bagNdx : (unsigned)sf->numIbag);
	}
	WID(f, "ibag"); W32(f, ibagN * 4);
	for (i = 0; i <= sf->numIbag; i++)
	{
		W16(f, i < sf->numIbag ? sf->ibag[i].genNdx : (unsigned)sf->numIgen);
		W16(f, i < sf->numIbag ? sf->ibag[i].modNdx : (unsigned)sf->numImod);
	}
	WID(f, "imod"); W32(f, imodN * 10);
	for (i = 0; i <= sf->numImod; i++)
	{
		const Mod* m = i < sf->numImod ? &sf->imod[i] : NULL;
		W16(f, m ? m->src : 0);
		W16(f, m ? m->dest : 0);
		W16(f, m ? (uint16_t)m->amount : 0);
		W16(f, m ? m->amtSrc : 0);
		W16(f, m ? m->trans : 0);
	}
	WID(f, "igen"); W32(f, igenN * 4);
	for (i = 0; i <= sf->numIgen; i++)
	{
		W16(f, i < sf->numIgen ? sf->igen[i].oper : 0);
		W16(f, i < sf->numIgen ? sf->igen[i].amount : 0);
	}

	WID(f, "shdr"); W32(f, shdrN * 46);
	for (i = 0; i <= sf->numSmp; i++)
	{
		char eos[20] = "EOS";
		const SampleHdr* h = i < sf->numSmp ? &sf->smp[i] : NULL;
		WName(f, h ? h->name : eos);
		W32(f, h ? h->start : 0);
		W32(f, h ? h->end : 0);
		W32(f, h ? h->loopStart : 0);
		W32(f, h ? h->loopEnd : 0);
		W32(f, h ? h->rate : 0);
		W8(f, h ? h->root : 0);
		W8(f, h ? (uint8_t)h->correction : 0);
		W16(f, 0);				/*sample link*/
		W16(f, h ? 1 : 0);		/*mono sample*/
	}

	i = ferror(f);
	fclose(f);
	return i == 0;
}
