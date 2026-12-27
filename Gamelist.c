/*GBA2MID ROM database (Gamelist.xml) loader*/
/*Format: gba2mid-xml-format-spec.md, version 1*/
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Gamelist.h"
#include "XML.h"

/* ------------------------------------------------------------------------- */
/* Engine and codec tables                                                   */
/* ------------------------------------------------------------------------- */

/*Indexed by EngineID*/
static const char* engineNames[ENGINE_COUNT] =
{
	"MP2K", "MOD", "PCM", "MVDK",
	"GAX", "KRAWALL", "MUSYX", "SMA", "SMF", "POLARIUM", "SAKURA", "KCEO",
	"KCEK", "RARE", "RADRIVER", "COOKSEY", "BROWNIE", "WEBFOOT", "GBAMODPLAY",
	"QUICKTHUNDER", "GBASS", "FUH", "ALPHADREAM", "KCEJ", "NATSUME",
	"ENGINESOFT", "TORUS", "CLICHE", "CHICKENSHOOT", "SOFTCREATIONS",
	"AJGONZALEZ", "AAS", "QUINTET", "FORMULA", "NES", "BRAINSTORM", "MAPLAY1", "SCM3LT", "UBISOFT", "POCKETSTUDIOS", "VISUALIMPACT", "UGBA", "SAMPLEMANAGER", "NMOD", "SIMILIS", "SONIX", "NICKEASTRIDGE", "LUCKYCHICKEN", "KHSTREAM", "UNKNOWN"
};

/*Engines whose XML attributes are specified (spec 4.1)*/
static int engine_is_specified(EngineID engine)
{
	return engine == ENGINE_MP2K || engine == ENGINE_MOD ||
		engine == ENGINE_PCM || engine == ENGINE_MVDK || engine == ENGINE_KCEO || engine == ENGINE_SMF ||
		engine == ENGINE_SMA || engine == ENGINE_POLARIUM || engine == ENGINE_SAKURA || engine == ENGINE_ALPHADREAM || engine == ENGINE_MUSYX || engine == ENGINE_RARE || engine == ENGINE_GAX || engine == ENGINE_KHSTREAM || engine == ENGINE_KRAWALL ||
		engine == ENGINE_GBAMODPLAY || engine == ENGINE_ENGINESOFT || engine == ENGINE_RADRIVER;
}

static const char* mp2kVariantNames[] = { "m4a", "neo", "neo-c9", "bitgen", "sennen" };

const char* gamelist_engine_name(EngineID engine)
{
	if (engine < 0 || engine >= ENGINE_COUNT)
		return "?";
	return engineNames[engine];
}

const char* gamelist_skip_reason(int skip)
{
	switch (skip)
	{
	case SKIP_NONE:				return "";
	case SKIP_INCOMPLETE:		return "entry is marked incomplete";
	case SKIP_UNKNOWN_ENGINE:	return "engine is not in the registry";
	case SKIP_RESERVED_ENGINE:	return "engine is reserved but not specified yet";
	case SKIP_BAD_VARIANT:		return "unknown MP2K variant";
	default:					return "?";
	}
}

/* ------------------------------------------------------------------------- */
/* Messages                                                                  */
/* ------------------------------------------------------------------------- */

static const char* listPath = "Gamelist.xml";
static int listVerbose = 0;

/*An error rejects the whole file*/
static void load_error(const struct xml_node* node, const char* format, ...)
{
	va_list args;

	printf("ERROR: %s line %lu: ", listPath, xml_node_line(node));
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
}

/*Load-time warnings are only shown with verbose set; the ones that matter
  for the ROM being converted are repeated by gamelist_check_rom.*/
static void load_warning(const struct xml_node* node, const char* format, ...)
{
	va_list args;

	if (!listVerbose)
		return;
	printf("WARNING: %s line %lu: ", listPath, xml_node_line(node));
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
}

/*Warnings and errors about a matched ROM*/
static void rom_message(const char* kind, const GLRom* rom, unsigned long line,
	const char* format, ...)
{
	va_list args;

	printf("%s: %s (line %lu): ", kind, rom->name ? rom->name : "?", line);
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
}

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static int is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*Copy a string without leading and trailing whitespace. Returns NULL on
  failure to allocate.*/
static char* copy_trimmed(const char* text)
{
	size_t length;
	char* copy;

	if (text == NULL)
		text = "";
	while (is_space(*text))
		text++;
	length = strlen(text);
	while (length > 0 && is_space(text[length - 1]))
		length--;

	copy = (char*)malloc(length + 1);
	if (copy == NULL)
		return NULL;
	memcpy(copy, text, length);
	copy[length] = 0;
	return copy;
}

/*Add one zeroed element to a growing array. Returns a pointer to it, or NULL
  if out of memory.*/
static void* array_add(void** array, size_t* count, size_t elementSize)
{
	void* grown = realloc(*array, (*count + 1) * elementSize);
	char* element;

	if (grown == NULL)
		return NULL;
	*array = grown;
	element = (char*)grown + (*count) * elementSize;
	memset(element, 0, elementSize);
	(*count)++;
	return element;
}

/*Parse a number: "0x" prefix = hexadecimal, otherwise decimal. Surrounding
  whitespace is allowed; anything else makes it invalid. Returns 1 if valid.*/
static int parse_number(const char* text, uint32_t* value)
{
	unsigned long long result = 0;
	int base = 10;
	int digits = 0;
	int digit;

	while (is_space(*text))
		text++;
	if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
	{
		base = 16;
		text += 2;
	}

	for (;; text++)
	{
		char c = *text;

		if (c >= '0' && c <= '9')
			digit = c - '0';
		else if (base == 16 && c >= 'a' && c <= 'f')
			digit = c - 'a' + 10;
		else if (base == 16 && c >= 'A' && c <= 'F')
			digit = c - 'A' + 10;
		else
			break;

		result = result * base + digit;
		if (result > 0xFFFFFFFFULL)
			return 0;
		digits++;
	}

	while (is_space(*text))
		text++;
	if (digits == 0 || *text != 0)
		return 0;

	*value = (uint32_t)result;
	return 1;
}

/*crc32 is always exactly 8 hex digits with no prefix*/
static int parse_crc(const char* text, uint32_t* value)
{
	uint32_t result = 0;
	int i;

	while (is_space(*text))
		text++;
	for (i = 0; i < 8; i++)
	{
		char c = text[i];
		int digit;

		if (c >= '0' && c <= '9')
			digit = c - '0';
		else if (c >= 'a' && c <= 'f')
			digit = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			digit = c - 'A' + 10;
		else
			return 0;
		result = (result << 4) | (uint32_t)digit;
	}
	text += 8;
	while (is_space(*text))
		text++;
	if (*text != 0)
		return 0;

	*value = result;
	return 1;
}

/*Read a numeric attribute.
  - present and valid: *value set, *present set (if given), returns 1
  - present and invalid: error, returns 0 (even in incomplete entries,
    because placeholders are not allowed)
  - absent: if required and not lenient, error and returns 0; else returns 1*/
static int number_attribute(const struct xml_node* node, const char* name,
	int required, int lenient, uint32_t* value, int* present)
{
	const char* text = xml_node_attribute(node, name);

	if (present != NULL)
		*present = 0;

	if (text == NULL)
	{
		if (required && !lenient)
		{
			load_error(node, "<%s> needs a %s attribute", xml_node_tag(node), name);
			return 0;
		}
		return 1;
	}

	if (!parse_number(text, value))
	{
		load_error(node, "%s=\"%s\" is not a number (use 0x for hexadecimal; "
			"leave unknown values out)", name, text);
		return 0;
	}
	if (present != NULL)
		*present = 1;
	return 1;
}

/*Copy an optional string attribute. Returns 0 only when out of memory.*/
static int string_attribute(const struct xml_node* node, const char* name, char** out)
{
	const char* text = xml_node_attribute(node, name);

	*out = NULL;
	if (text == NULL)
		return 1;
	*out = copy_trimmed(text);
	if (*out == NULL)
	{
		load_error(node, "out of memory");
		return 0;
	}
	return 1;
}

/*status="incomplete" check. Returns 1 if the element is incomplete.*/
static int is_incomplete(const struct xml_node* node)
{
	const char* status = xml_node_attribute(node, "status");

	if (status == NULL)
		return 0;
	if (strcmp(status, "incomplete") == 0)
		return 1;
	load_warning(node, "unknown status=\"%s\" ignored", status);
	return 0;
}

/*Warn about attributes the format does not define for this element. The list
  is NULL-terminated; "status" is always allowed.*/
static void check_attributes(const struct xml_node* node, const char* const* known)
{
	size_t i;
	size_t k;

	for (i = 0; i < xml_node_attributes(node); i++)
	{
		const char* name = xml_node_attribute_name(node, i);
		int found = strcmp(name, "status") == 0;

		for (k = 0; !found && known[k] != NULL; k++)
			found = strcmp(name, known[k]) == 0;
		if (!found)
			load_warning(node, "unknown attribute %s on <%s> ignored", name, xml_node_tag(node));
	}
}

/* ------------------------------------------------------------------------- */
/* Engine-specific program contents                                          */
/* ------------------------------------------------------------------------- */

static int parse_mp2k(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name",
		"table", "entries", "samples", NULL };
	const char* samples;
	size_t i;
	int v;

	check_attributes(node, known);

	/*Variant*/
	program->mp2kVariant = MP2K_VARIANT_NONE;
	if (program->variant == NULL)
	{
		if (!lenient)
		{
			load_error(node, "MP2K program needs a variant attribute");
			return 0;
		}
	}
	else
	{
		for (v = 0; v < (int)(sizeof(mp2kVariantNames) / sizeof(mp2kVariantNames[0])); v++)
		{
			if (strcmp(program->variant, mp2kVariantNames[v]) == 0)
				program->mp2kVariant = (MP2KVariant)v;
		}
		if (program->mp2kVariant == MP2K_VARIANT_NONE)
		{
			load_warning(node, "unknown MP2K variant \"%s\"; program skipped", program->variant);
			if (program->skip == SKIP_NONE)
				program->skip = SKIP_BAD_VARIANT;
		}
	}

	if (!number_attribute(node, "table", 1, lenient, &program->table, NULL))
		return 0;
	if (!number_attribute(node, "entries", 1, lenient, &program->entries, NULL))
		return 0;
	if (xml_node_attribute(node, "entries") != NULL && program->entries == 0)
	{
		load_error(node, "entries=\"0\": a song table has at least one entry");
		return 0;
	}

	/*Sample extensions: comma-separated list*/
	samples = xml_node_attribute(node, "samples");
	if (samples != NULL)
	{
		const char* p = samples;

		while (*p)
		{
			const char* start;
			size_t length;

			while (*p == ',' || is_space(*p))
				p++;
			start = p;
			while (*p && *p != ',' && !is_space(*p))
				p++;
			length = (size_t)(p - start);
			if (length == 0)
				continue;

			if (length == 8 && memcmp(start, "gs-synth", 8) == 0)
				program->sampleFlags |= MP2K_SAMPLES_GS_SYNTH;
			else if (length == 4 && memcmp(start, "dpcm", 4) == 0)
				program->sampleFlags |= MP2K_SAMPLES_DPCM;
			else
				load_warning(node, "unknown sample extension \"%.*s\" ignored", (int)length, start);
		}
	}

	/*Children*/
	for (i = 0; i < xml_node_children(node); i++)
	{
		const struct xml_node* child = xml_node_child(node, i);
		const char* tag = xml_node_tag(child);

		if (strcmp(tag, "voicegroup") == 0)
		{
			static const char* const knownVG[] = { "addr", "name", NULL };
			GLVoicegroup* vg = (GLVoicegroup*)array_add((void**)&program->voicegroups,
				&program->numVoicegroups, sizeof(GLVoicegroup));

			if (vg == NULL)
			{
				load_error(child, "out of memory");
				return 0;
			}
			check_attributes(child, knownVG);
			vg->line = xml_node_line(child);
			if (!number_attribute(child, "addr", 1, lenient, &vg->addr, NULL))
				return 0;
			if (!string_attribute(child, "name", &vg->name))
				return 0;
		}
		else if (strcmp(tag, "song") == 0)
		{
			static const char* const knownSong[] = { "index", "name", NULL };
			int hasIndex;
			size_t s;
			GLSong* song = (GLSong*)array_add((void**)&program->songs,
				&program->numSongs, sizeof(GLSong));

			if (song == NULL)
			{
				load_error(child, "out of memory");
				return 0;
			}
			check_attributes(child, knownSong);
			song->line = xml_node_line(child);
			if (!number_attribute(child, "index", 1, lenient, &song->index, &hasIndex))
				return 0;
			if (!string_attribute(child, "name", &song->name))
				return 0;
			if (song->name == NULL && !lenient)
			{
				load_error(child, "<song> needs a name attribute");
				return 0;
			}
			if (hasIndex && program->entries != 0 && song->index >= program->entries)
			{
				load_error(child, "song index %lu is past the end of the table (%lu entries)",
					(unsigned long)song->index, (unsigned long)program->entries);
				return 0;
			}
			for (s = 0; hasIndex && s + 1 < program->numSongs; s++)
			{
				if (program->songs[s].index == song->index)
				{
					load_error(child, "song index %lu is named twice (also line %lu)",
						(unsigned long)song->index, program->songs[s].line);
					return 0;
				}
			}
		}
		else
			load_warning(child, "unknown element <%s> in an MP2K program ignored", tag);
	}

	return 1;
}

static int parse_mod(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", NULL };
	static const char* const knownMod[] = { "addr", "name", "channels", "samples", NULL };
	const struct xml_node* mods = NULL;
	size_t i;

	check_attributes(node, known);

	for (i = 0; i < xml_node_children(node); i++)
	{
		const struct xml_node* child = xml_node_child(node, i);

		if (strcmp(xml_node_tag(child), "mods") == 0)
		{
			if (mods != NULL)
			{
				load_error(child, "more than one <mods> in a program");
				return 0;
			}
			mods = child;
		}
		else
			load_warning(child, "unknown element <%s> in a MOD program ignored", xml_node_tag(child));
	}

	if (mods == NULL)
	{
		if (!lenient)
		{
			load_error(node, "MOD program needs a <mods> list");
			return 0;
		}
		return 1;
	}

	for (i = 0; i < xml_node_children(mods); i++)
	{
		const struct xml_node* child = xml_node_child(mods, i);
		GLMod* mod;

		if (strcmp(xml_node_tag(child), "mod") != 0)
		{
			load_warning(child, "unknown element <%s> in <mods> ignored", xml_node_tag(child));
			continue;
		}

		mod = (GLMod*)array_add((void**)&program->mods, &program->numMods, sizeof(GLMod));
		if (mod == NULL)
		{
			load_error(child, "out of memory");
			return 0;
		}
		check_attributes(child, knownMod);
		mod->line = xml_node_line(child);
		if (!number_attribute(child, "addr", 1, lenient, &mod->addr, NULL))
			return 0;
		if (!string_attribute(child, "name", &mod->name))
			return 0;
		if (!number_attribute(child, "channels", 0, lenient, &mod->channels, &mod->hasChannels))
			return 0;
		if (!number_attribute(child, "samples", 0, lenient, &mod->samples, &mod->hasSamples))
			return 0;
		if (mod->hasChannels && (mod->channels == 0 || mod->channels > 32))
		{
			load_error(child, "channels=\"%lu\" is out of range", (unsigned long)mod->channels);
			return 0;
		}
	}

	if (program->numMods == 0 && !lenient)
	{
		load_error(mods, "<mods> is empty");
		return 0;
	}
	return 1;
}

static int parse_pcm(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", NULL };
	static const char* const knownSample[] = { "addr", "len", "rate", "format", "codec",
		"blockSize", "loopStart", "loopEnd", "name", NULL };
	const struct xml_node* samples = NULL;
	size_t i;

	check_attributes(node, known);

	for (i = 0; i < xml_node_children(node); i++)
	{
		const struct xml_node* child = xml_node_child(node, i);

		if (strcmp(xml_node_tag(child), "samples") == 0)
		{
			if (samples != NULL)
			{
				load_error(child, "more than one <samples> in a program");
				return 0;
			}
			samples = child;
		}
		else
			load_warning(child, "unknown element <%s> in a PCM program ignored", xml_node_tag(child));
	}

	if (samples == NULL)
	{
		if (!lenient)
		{
			load_error(node, "PCM program needs a <samples> list");
			return 0;
		}
		return 1;
	}

	for (i = 0; i < xml_node_children(samples); i++)
	{
		const struct xml_node* child = xml_node_child(samples, i);
		const char* format;
		int hasStart;
		int hasEnd;
		int isM4A;
		GLSample* sample;

		if (strcmp(xml_node_tag(child), "sample") != 0)
		{
			load_warning(child, "unknown element <%s> in <samples> ignored", xml_node_tag(child));
			continue;
		}

		sample = (GLSample*)array_add((void**)&program->samples, &program->numSamples, sizeof(GLSample));
		if (sample == NULL)
		{
			load_error(child, "out of memory");
			return 0;
		}
		check_attributes(child, knownSample);
		sample->line = xml_node_line(child);
		sample->format = PCM_FORMAT_NONE;

		format = xml_node_attribute(child, "format");
		isM4A = format != NULL && strcmp(format, "m4a") == 0;		/*len and rate come from the header*/
		if (!number_attribute(child, "addr", 1, lenient, &sample->addr, NULL) ||
			!number_attribute(child, "len", !isM4A, lenient, &sample->len, NULL) ||
			!number_attribute(child, "rate", !isM4A, lenient, &sample->rate, NULL) ||
			!number_attribute(child, "blockSize", 0, lenient, &sample->blockSize, &sample->hasBlockSize) ||
			!number_attribute(child, "loopStart", 0, lenient, &sample->loopStart, &hasStart) ||
			!number_attribute(child, "loopEnd", 0, lenient, &sample->loopEnd, &hasEnd) ||
			!string_attribute(child, "codec", &sample->codec) ||
			!string_attribute(child, "name", &sample->name))
			return 0;

		if (format == NULL)
		{
			if (!lenient)
			{
				load_error(child, "<sample> needs a format attribute");
				return 0;
			}
		}
		else if (strcmp(format, "s8") == 0)
			sample->format = PCM_S8;
		else if (strcmp(format, "u8") == 0)
			sample->format = PCM_U8;
		else if (strcmp(format, "adpcm") == 0)
			sample->format = PCM_ADPCM;
		else if (strcmp(format, "m4a") == 0)
			sample->format = PCM_M4A;
		else
		{
			load_error(child, "unknown format=\"%s\" (s8, u8, adpcm or m4a)", format);
			return 0;
		}

		if (sample->format == PCM_ADPCM && sample->codec == NULL && !lenient)
		{
			load_error(child, "an adpcm sample needs a codec attribute");
			return 0;
		}
		if (xml_node_attribute(child, "len") != NULL && sample->len == 0)
		{
			load_error(child, "len=\"0\"");
			return 0;
		}
		if (xml_node_attribute(child, "rate") != NULL && sample->rate == 0)
		{
			load_error(child, "rate=\"0\"");
			return 0;
		}
		if (hasStart != hasEnd)
		{
			load_error(child, "give both loopStart and loopEnd, or neither");
			return 0;
		}
		sample->hasLoop = hasStart;
		if (sample->hasLoop && sample->loopEnd <= sample->loopStart)
		{
			load_error(child, "loopEnd must be after loopStart");
			return 0;
		}
	}

	if (program->numSamples == 0 && !lenient)
	{
		load_error(samples, "<samples> is empty");
		return 0;
	}
	return 1;
}

static int parse_mvdk(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name",
		"songTable", "sfxTable", "instruments", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "MVDK programs have no child elements; ignored");

	return number_attribute(node, "songTable", 1, lenient, &program->songTable, NULL) &&
		number_attribute(node, "sfxTable", 1, lenient, &program->sfxTable, NULL) &&
		number_attribute(node, "instruments", 1, lenient, &program->instruments, NULL);
}

static int parse_smf(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name",
		"table", "entries", "banks", "numBanks", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "SMF programs have no child elements; ignored");
	if (program->variant != NULL)
	{
		load_warning(node, "unknown SMF variant \"%s\"; program skipped", program->variant);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_BAD_VARIANT;
	}
	if (!number_attribute(node, "table", 1, lenient, &program->table, NULL) ||
		!number_attribute(node, "entries", 1, lenient, &program->entries, NULL) ||
		!number_attribute(node, "banks", 1, lenient, &program->banks, NULL) ||
		!number_attribute(node, "numBanks", 1, lenient, &program->numBanks, NULL))
		return 0;
	if (!lenient && (program->entries == 0 || program->numBanks == 0 || program->numBanks > 256))
	{
		load_error(node, "entries must be at least 1 and numBanks 1-256");
		return 0;
	}
	return 1;
}

static int parse_sma(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", "table", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "SMA programs have no child elements; ignored");
	program->smaVersion = 2;
	if (program->variant != NULL)
	{
		if (strcmp(program->variant, "sma2") == 0)
			program->smaVersion = 1;
		else
		{
			load_warning(node, "unknown SMA variant \"%s\"; program skipped", program->variant);
			if (program->skip == SKIP_NONE)
				program->skip = SKIP_BAD_VARIANT;
		}
	}
	return number_attribute(node, "table", 1, lenient, &program->table, NULL);
}

static int parse_polarium(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", "table", "songs", "entries", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "POLARIUM programs have no child elements; ignored");
	program->polariumVersion = 1;
	if (program->variant != NULL)
	{
		if (strcmp(program->variant, "digidrive") == 0)
			program->polariumVersion = 2;
		else
		{
			load_warning(node, "unknown POLARIUM variant \"%s\"; program skipped", program->variant);
			if (program->skip == SKIP_NONE)
				program->skip = SKIP_BAD_VARIANT;
		}
	}
	return number_attribute(node, "table", 1, lenient, &program->table, NULL) &&
		number_attribute(node, "songs", 1, lenient, &program->songTable, NULL) &&
		number_attribute(node, "entries", 1, lenient, &program->entries, NULL);
}

static int parse_sakura(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", "table", "entries",
		"instruments", "drumInsts", "drumKits", "envelopes", "samples", "numSamples", "waves", "noise", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "SAKURA programs have no child elements; ignored");
	if (program->variant != NULL)
	{
		load_warning(node, "unknown SAKURA variant \"%s\"; program skipped", program->variant);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_BAD_VARIANT;
	}
	return number_attribute(node, "table", 1, lenient, &program->table, NULL) &&
		number_attribute(node, "entries", 1, lenient, &program->entries, NULL) &&
		number_attribute(node, "instruments", 1, lenient, &program->instruments, NULL) &&
		number_attribute(node, "drumInsts", 1, lenient, &program->drumInsts, NULL) &&
		number_attribute(node, "drumKits", 1, lenient, &program->drumKits, NULL) &&
		number_attribute(node, "envelopes", 1, lenient, &program->volEnvs, NULL) &&
		number_attribute(node, "samples", 1, lenient, &program->sampleBase, NULL) &&
		number_attribute(node, "numSamples", 1, lenient, &program->numSamples2, NULL) &&
		number_attribute(node, "waves", 1, lenient, &program->waves, NULL) &&
		number_attribute(node, "noise", 1, lenient, &program->noiseTable, NULL);
}

static int parse_alphadream(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", "table", "entries",
		"sfxTable", "sfxEntries", "instruments", "samples", "numSamples", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "ALPHADREAM programs have no child elements; ignored");
	program->alphaDrmVersion = 3;
	if (program->variant != NULL)
	{
		if (strcmp(program->variant, "htrr") == 0)
			program->alphaDrmVersion = 1;
		else if (strcmp(program->variant, "hthhg") == 0)
			program->alphaDrmVersion = 2;
		else
		{
			load_warning(node, "unknown ALPHADREAM variant \"%s\"; program skipped", program->variant);
			if (program->skip == SKIP_NONE)
				program->skip = SKIP_BAD_VARIANT;
		}
	}
	return number_attribute(node, "table", 1, lenient, &program->table, NULL) &&
		number_attribute(node, "entries", 1, lenient, &program->entries, NULL) &&
		number_attribute(node, "sfxTable", 0, lenient, &program->sfxTable, NULL) &&
		number_attribute(node, "sfxEntries", 0, lenient, &program->sfxEntries, NULL) &&
		number_attribute(node, "instruments", 1, lenient, &program->instruments, NULL) &&
		number_attribute(node, "samples", 1, lenient, &program->sampleBase, NULL) &&
		number_attribute(node, "numSamples", 1, lenient, &program->numSamples2, NULL);
}

static int parse_musyx(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", "table", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "MUSYX programs have no child elements; ignored");
	if (program->variant != NULL)
	{
		load_warning(node, "unknown MUSYX variant \"%s\"; program skipped", program->variant);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_BAD_VARIANT;
	}
	return number_attribute(node, "table", 1, lenient, &program->table, NULL);
}

static int parse_rare(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", "table", "entries",
		"sfxTable", "sfxEntries", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "RARE programs have no child elements; ignored");
	program->rareVersion = 2;
	if (program->variant != NULL)
	{
		if (strcmp(program->variant, "old") == 0)
			program->rareVersion = 1;
		else
		{
			load_warning(node, "unknown RARE variant \"%s\"; program skipped", program->variant);
			if (program->skip == SKIP_NONE)
				program->skip = SKIP_BAD_VARIANT;
		}
	}
	return number_attribute(node, "table", 1, lenient, &program->table, NULL) &&
		number_attribute(node, "entries", 1, lenient, &program->entries, NULL) &&
		number_attribute(node, "sfxTable", 0, lenient, &program->sfxTable, NULL) &&
		number_attribute(node, "sfxEntries", 0, lenient, &program->sfxEntries, NULL);
}

static int parse_gax(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", NULL };

	(void)lenient;
	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "GAX programs have no child elements; ignored");
	if (program->variant != NULL)
	{
		load_warning(node, "unknown GAX variant \"%s\"; program skipped", program->variant);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_BAD_VARIANT;
	}
	/*songs and the effect bank are found by their structure in the part*/
	return 1;
}

static int parse_krawall(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", NULL };

	(void)lenient;
	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "KRAWALL programs have no child elements; ignored");
	if (program->variant != NULL)
	{
		load_warning(node, "unknown KRAWALL variant \"%s\"; program skipped", program->variant);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_BAD_VARIANT;
	}
	/*modules, samples and instruments are found by their structure in the part*/
	return 1;
}

static int parse_enginesoft(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", NULL };

	(void)lenient;
	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "ENGINESOFT programs have no child elements; ignored");
	if (program->variant != NULL)
	{
		load_warning(node, "unknown ENGINESOFT variant \"%s\"; program skipped", program->variant);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_BAD_VARIANT;
	}
	/*music and sound effect banks are found by their structure in the part*/
	return 1;
}

static int parse_radriver(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", NULL };

	(void)lenient;
	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "RADRIVER programs have no child elements; ignored");
	if (program->variant != NULL)
	{
		load_warning(node, "unknown RADRIVER variant \"%s\"; program skipped", program->variant);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_BAD_VARIANT;
	}
	/*the sound banks, music streams and mix rate are found in the ROM*/
	return 1;
}

static int parse_gbamodplay(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", "sfxRate", NULL };
	static const char* const knownSfx[] = { "id", "to", "rate", NULL };
	size_t i;

	check_attributes(node, known);
	/*the rate the game's code passes when it plays a sound effect, where the bank does not give one*/
	if (!number_attribute(node, "sfxRate", 0, lenient, &program->rate, NULL))
		return 0;
	/*<sfx id="n" [to="m"] rate="Hz"/>: effects the game plays at another rate (kept in samples: addr = the first id, len = the last)*/
	for (i = 0; i < xml_node_children(node); i++)
	{
		const struct xml_node* child = xml_node_child(node, i);
		GLSample* sfx;
		if (strcmp(xml_node_tag(child), "sfx") != 0)
		{
			load_warning(child, "unknown element <%s> in a GBAMODPLAY program ignored", xml_node_tag(child));
			continue;
		}
		sfx = (GLSample*)array_add((void**)&program->samples, &program->numSamples, sizeof(GLSample));
		if (sfx == NULL)
		{
			load_error(child, "out of memory");
			return 0;
		}
		check_attributes(child, knownSfx);
		sfx->line = xml_node_line(child);
		if (!number_attribute(child, "id", 1, lenient, &sfx->addr, NULL) ||
			!number_attribute(child, "rate", 1, lenient, &sfx->rate, NULL) ||
			!number_attribute(child, "to", 0, lenient, &sfx->len, NULL))
			return 0;
		if (sfx->len < sfx->addr)
			sfx->len = sfx->addr;
	}
	if (program->variant != NULL)
	{
		load_warning(node, "unknown GBAMODPLAY variant \"%s\"; program skipped", program->variant);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_BAD_VARIANT;
	}
	/*modules, sample banks and sound effect banks are found by their structure in the part*/
	return 1;
}

static int parse_khstream(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name", "table", "decoder", "rate", NULL };

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "KHSTREAM programs have no child elements; ignored");
	return number_attribute(node, "table", 1, lenient, &program->table, NULL) &&
		number_attribute(node, "decoder", 1, lenient, &program->decoder, NULL) &&
		number_attribute(node, "rate", 1, lenient, &program->rate, NULL);
}

static int parse_kceo(const struct xml_node* node, GLProgram* program, int lenient)
{
	static const char* const known[] = { "id", "engine", "variant", "name",
		"table", "entries", "banks", "numBanks", "samples", "waves",
		"sceneLists", "sceneSizes", "sceneSamples", NULL };
	const char* list;

	check_attributes(node, known);
	if (xml_node_children(node) > 0)
		load_warning(node, "KCEO programs have no child elements; ignored");

	if (program->variant != NULL)
	{
		if (strcmp(program->variant, "late") == 0)
			program->kceoLate = 1;
		else
		{
			load_warning(node, "unknown KCEO variant \"%s\"; program skipped", program->variant);
			if (program->skip == SKIP_NONE)
				program->skip = SKIP_BAD_VARIANT;
		}
	}

	if (!number_attribute(node, "table", 1, lenient, &program->table, NULL) ||
		!number_attribute(node, "entries", 1, lenient, &program->entries, NULL) ||
		!number_attribute(node, "banks", 1, lenient, &program->banks, NULL) ||
		!number_attribute(node, "numBanks", 1, lenient, &program->numBanks, NULL) ||
		!number_attribute(node, "samples", 1, lenient, &program->sampleBase, NULL) ||
		!number_attribute(node, "waves", 0, lenient, &program->waves, NULL) ||
		!number_attribute(node, "sceneLists", 0, lenient, &program->sceneLists, NULL) ||
		!number_attribute(node, "sceneSizes", 0, lenient, &program->sceneSizes, NULL))
		return 0;

	/*sceneSamples: one address for each song's sample set, separated by spaces*/
	list = xml_node_attribute(node, "sceneSamples");
	if (list != NULL)
	{
		char word[32];
		int n;
		while (*list != '\0')
		{
			while (*list == ' ' || *list == '\t' || *list == '\n' || *list == '\r' || *list == ',')
				list++;
			if (*list == '\0')
				break;
			for (n = 0; *list != '\0' && *list != ' ' && *list != '\t' && *list != '\n' && *list != '\r' && *list != ','; list++)
				if (n < (int)sizeof(word) - 1)
					word[n++] = *list;
			word[n] = '\0';
			if (program->numSceneSamples >= 16 || !parse_number(word, &program->sceneSamples[program->numSceneSamples]))
			{
				load_error(node, "sceneSamples must be at most 16 numbers separated by spaces");
				return 0;
			}
			program->numSceneSamples++;
		}
		if (program->sceneLists == 0 || program->sceneSizes == 0)
		{
			load_error(node, "sceneSamples needs sceneLists and sceneSizes");
			return 0;
		}
	}
	if (!lenient && (program->entries == 0 || program->numBanks == 0 || program->numBanks > 8))
	{
		load_error(node, "entries must be at least 1 and numBanks 1-8");
		return 0;
	}
	return 1;
}

/* ------------------------------------------------------------------------- */
/* <program>, <unpack>, <part>, <rom>                                        */
/* ------------------------------------------------------------------------- */

static int parse_program(const struct xml_node* node, GLProgram* program, int lenient)
{
	const char* engine;
	int e;

	program->line = xml_node_line(node);
	program->engine = ENGINE_NONE;
	program->incomplete = is_incomplete(node);
	if (lenient || program->incomplete)
	{
		lenient = 1;
		program->skip = SKIP_INCOMPLETE;
	}

	if (!number_attribute(node, "id", 1, lenient, &program->id, &program->hasId))
		return 0;
	if (!string_attribute(node, "variant", &program->variant) ||
		!string_attribute(node, "name", &program->name) ||
		!string_attribute(node, "engine", &program->engineName))
		return 0;

	engine = program->engineName;
	if (engine == NULL)
	{
		if (!lenient)
		{
			load_error(node, "<program> needs an engine attribute");
			return 0;
		}
		return 1;
	}

	for (e = 0; e < ENGINE_COUNT; e++)
	{
		if (strcmp(engine, engineNames[e]) == 0)
			program->engine = (EngineID)e;
	}

	if (program->engine == ENGINE_NONE)
	{
		load_warning(node, "unknown engine \"%s\"; program skipped", engine);
		if (program->skip == SKIP_NONE)
			program->skip = SKIP_UNKNOWN_ENGINE;
		return 1;
	}

	if (!engine_is_specified(program->engine))
	{
		/*Attributes of reserved engines are not specified, so they are not
		  checked. Without status="incomplete" this is a database error.*/
		if (program->skip == SKIP_NONE)
		{
			load_warning(node, "engine %s is reserved but not specified yet; "
				"the program should carry status=\"incomplete\"", engine);
			program->skip = SKIP_RESERVED_ENGINE;
		}
		return 1;
	}

	switch (program->engine)
	{
	case ENGINE_MP2K:	return parse_mp2k(node, program, lenient);
	case ENGINE_MOD:	return parse_mod(node, program, lenient);
	case ENGINE_PCM:	return parse_pcm(node, program, lenient);
	case ENGINE_MVDK:	return parse_mvdk(node, program, lenient);
	case ENGINE_KCEO:	return parse_kceo(node, program, lenient);
	case ENGINE_SMF:	return parse_smf(node, program, lenient);
	case ENGINE_SMA:	return parse_sma(node, program, lenient);
	case ENGINE_POLARIUM:	return parse_polarium(node, program, lenient);
	case ENGINE_SAKURA:	return parse_sakura(node, program, lenient);
	case ENGINE_ALPHADREAM:	return parse_alphadream(node, program, lenient);
	case ENGINE_MUSYX:	return parse_musyx(node, program, lenient);
	case ENGINE_RARE:	return parse_rare(node, program, lenient);
	case ENGINE_GAX:	return parse_gax(node, program, lenient);
	case ENGINE_KHSTREAM:	return parse_khstream(node, program, lenient);
	case ENGINE_KRAWALL:	return parse_krawall(node, program, lenient);
	case ENGINE_GBAMODPLAY:	return parse_gbamodplay(node, program, lenient);
	case ENGINE_ENGINESOFT:	return parse_enginesoft(node, program, lenient);
	case ENGINE_RADRIVER:	return parse_radriver(node, program, lenient);
	default:			return 1;
	}
}

static int parse_unpack(const struct xml_node* node, GLUnpack* unpack, int lenient)
{
	static const char* const known[] = { "src", "dest", "codec", "size", NULL };
	const char* codec;

	check_attributes(node, known);
	unpack->line = xml_node_line(node);
	unpack->codec = CODEC_NONE;

	if (!number_attribute(node, "src", 1, lenient, &unpack->src, NULL) ||
		!number_attribute(node, "dest", 1, lenient, &unpack->dest, NULL) ||
		!number_attribute(node, "size", 0, lenient, &unpack->size, &unpack->hasSize) ||
		!string_attribute(node, "codec", &unpack->codecName))
		return 0;

	codec = unpack->codecName;
	if (codec == NULL)
	{
		if (!lenient)
		{
			load_error(node, "<unpack> needs a codec attribute");
			return 0;
		}
		return 1;
	}

	if (strcmp(codec, "lz77") == 0)
		unpack->codec = CODEC_LZ77;
	else if (strcmp(codec, "huff") == 0)
		unpack->codec = CODEC_HUFF;
	else if (strcmp(codec, "rle") == 0)
		unpack->codec = CODEC_RLE;
	else if (strcmp(codec, "diff8") == 0)
		unpack->codec = CODEC_DIFF8;
	else if (strcmp(codec, "diff16") == 0)
		unpack->codec = CODEC_DIFF16;
	else if (strncmp(codec, "custom:", 7) == 0 && codec[7] != 0)
		unpack->codec = CODEC_CUSTOM;
	else
		load_warning(node, "unknown codec \"%s\"; step skipped", codec);

	return 1;
}

static int parse_part(const struct xml_node* node, GLPart* part, int lenient)
{
	static const char* const known[] = { "id", "name", "type", "fileOfs", "size", "load", NULL };
	const char* type;
	int hasSize;
	int hasLoad;
	size_t i;
	size_t j;

	check_attributes(node, known);
	part->line = xml_node_line(node);
	part->incomplete = is_incomplete(node);
	if (part->incomplete)
		lenient = 1;

	if (!number_attribute(node, "id", 1, lenient, &part->id, &part->hasId) ||
		!string_attribute(node, "name", &part->name) ||
		!number_attribute(node, "fileOfs", 0, lenient, &part->fileOfs, &part->hasFileOfs) ||
		!number_attribute(node, "size", 0, lenient, &part->size, &hasSize) ||
		!number_attribute(node, "load", 0, lenient, &part->load, &hasLoad))
		return 0;

	type = xml_node_attribute(node, "type");
	if (type == NULL || strcmp(type, "cart") == 0)
		part->type = PART_CART;
	else if (strcmp(type, "multiboot") == 0)
		part->type = PART_MULTIBOOT;
	else
	{
		load_error(node, "unknown type=\"%s\" (cart or multiboot)", type);
		return 0;
	}

	if (part->type == PART_MULTIBOOT)
	{
		if (!part->hasFileOfs && !lenient)
		{
			load_error(node, "a multiboot part needs a fileOfs attribute");
			return 0;
		}
		if (!hasSize)
			part->size = 0x40000;
		if (!hasLoad)
			part->load = 0x02000000;
		if (part->size == 0)
		{
			load_error(node, "size=\"0\"");
			return 0;
		}
	}
	else if (part->hasFileOfs || hasSize || hasLoad)
		load_warning(node, "fileOfs, size and load only apply to multiboot parts; ignored");

	for (i = 0; i < xml_node_children(node); i++)
	{
		const struct xml_node* child = xml_node_child(node, i);
		const char* tag = xml_node_tag(child);

		if (strcmp(tag, "unpack") == 0)
		{
			GLUnpack* unpack;

			if (part->numPrograms > 0)
				load_warning(child, "<unpack> after a <program>: steps still run before all handlers");
			unpack = (GLUnpack*)array_add((void**)&part->unpacks, &part->numUnpacks, sizeof(GLUnpack));
			if (unpack == NULL)
			{
				load_error(child, "out of memory");
				return 0;
			}
			if (!parse_unpack(child, unpack, lenient))
				return 0;
		}
		else if (strcmp(tag, "program") == 0)
		{
			GLProgram* program = (GLProgram*)array_add((void**)&part->programs,
				&part->numPrograms, sizeof(GLProgram));

			if (program == NULL)
			{
				load_error(child, "out of memory");
				return 0;
			}
			if (!parse_program(child, program, lenient))
				return 0;

			/*Duplicate program id within the part*/
			for (j = 0; program->hasId && j + 1 < part->numPrograms; j++)
			{
				if (part->programs[j].hasId && part->programs[j].id == program->id)
				{
					load_error(child, "program id %lu is used twice in this part (also line %lu)",
						(unsigned long)program->id, part->programs[j].line);
					return 0;
				}
			}
		}
		else
			load_warning(child, "unknown element <%s> in <part> ignored", tag);
	}

	if (part->numPrograms == 0 && !lenient)
	{
		load_error(node, "a part needs at least one <program>");
		return 0;
	}
	return 1;
}

/*Text of a single-instance child element such as <name>. Returns 0 on error
  (duplicate element or out of memory); *out is NULL if the element is absent.*/
static int single_text(const struct xml_node* rom, const char* tag, char** out)
{
	const struct xml_node* found = NULL;
	size_t i;

	*out = NULL;
	for (i = 0; i < xml_node_children(rom); i++)
	{
		const struct xml_node* child = xml_node_child(rom, i);

		if (strcmp(xml_node_tag(child), tag) != 0)
			continue;
		if (found != NULL)
		{
			load_error(child, "more than one <%s> in a <rom> (first on line %lu)", tag, xml_node_line(found));
			return 0;
		}
		found = child;
		if (xml_node_children(child) > 0)
		{
			load_error(child, "<%s> must contain only text", tag);
			return 0;
		}
	}

	if (found == NULL)
		return 1;
	*out = copy_trimmed(xml_node_text(found));
	if (*out == NULL)
	{
		load_error(found, "out of memory");
		return 0;
	}
	return 1;
}

static int parse_rom(const struct xml_node* node, GLRom* rom)
{
	static const char* const known[] = { NULL };
	const struct xml_node* parts = NULL;
	char* gameCode = NULL;
	char* rev = NULL;
	char* crc = NULL;
	int lenient;
	int ok = 0;
	size_t i;
	size_t j;

	check_attributes(node, known);
	rom->line = xml_node_line(node);
	rom->incomplete = is_incomplete(node);
	lenient = rom->incomplete;

	if (!single_text(node, "name", &rom->name) ||
		!single_text(node, "notes", &rom->notes) ||
		!single_text(node, "gamecode", &gameCode) ||
		!single_text(node, "rev", &rev) ||
		!single_text(node, "crc32", &crc))
		goto done;

	if (rom->name == NULL || rom->name[0] == 0)
	{
		if (!lenient)
		{
			load_error(node, "<rom> needs a <name>");
			goto done;
		}
	}

	if (gameCode != NULL)
	{
		if (strlen(gameCode) != 4)
		{
			load_error(node, "<gamecode>%s</gamecode> is not 4 characters", gameCode);
			goto done;
		}
		memcpy(rom->gameCode, gameCode, 5);
		rom->hasGameCode = 1;
	}
	else if (!lenient)
	{
		load_error(node, "<rom> needs a <gamecode>");
		goto done;
	}

	if (rev != NULL)
	{
		if (!parse_number(rev, &rom->rev) || rom->rev > 0xFF)
		{
			load_error(node, "<rev>%s</rev> is not a header version byte", rev);
			goto done;
		}
		rom->hasRev = 1;
	}
	else if (!lenient)
	{
		load_error(node, "<rom> needs a <rev>");
		goto done;
	}

	if (crc != NULL)
	{
		if (!parse_crc(crc, &rom->crc32))
		{
			load_error(node, "<crc32>%s</crc32> is not 8 hex digits", crc);
			goto done;
		}
		rom->hasCrc = 1;
	}
	else if (!lenient)
	{
		load_error(node, "<rom> needs a <crc32>");
		goto done;
	}

	/*Other children*/
	for (i = 0; i < xml_node_children(node); i++)
	{
		const struct xml_node* child = xml_node_child(node, i);
		const char* tag = xml_node_tag(child);

		if (strcmp(tag, "parts") == 0)
		{
			if (parts != NULL)
			{
				load_error(child, "more than one <parts> in a <rom>");
				goto done;
			}
			parts = child;
		}
		else if (strcmp(tag, "name") != 0 && strcmp(tag, "notes") != 0 &&
			strcmp(tag, "gamecode") != 0 && strcmp(tag, "rev") != 0 &&
			strcmp(tag, "crc32") != 0)
			load_warning(child, "unknown element <%s> in <rom> ignored", tag);
	}

	if (parts == NULL)
	{
		if (!lenient)
		{
			load_error(node, "<rom> needs a <parts> list");
			goto done;
		}
	}
	else
	{
		for (i = 0; i < xml_node_children(parts); i++)
		{
			const struct xml_node* child = xml_node_child(parts, i);
			GLPart* part;

			if (strcmp(xml_node_tag(child), "part") != 0)
			{
				load_warning(child, "unknown element <%s> in <parts> ignored", xml_node_tag(child));
				continue;
			}

			part = (GLPart*)array_add((void**)&rom->parts, &rom->numParts, sizeof(GLPart));
			if (part == NULL)
			{
				load_error(child, "out of memory");
				goto done;
			}
			if (!parse_part(child, part, lenient))
				goto done;

			/*Duplicate part id within the ROM*/
			for (j = 0; part->hasId && j + 1 < rom->numParts; j++)
			{
				if (rom->parts[j].hasId && rom->parts[j].id == part->id)
				{
					load_error(child, "part id %lu is used twice in this ROM (also line %lu)",
						(unsigned long)part->id, rom->parts[j].line);
					goto done;
				}
			}
		}

		if (rom->numParts == 0 && !lenient)
		{
			load_error(parts, "<parts> needs at least one <part>");
			goto done;
		}
	}

	ok = 1;

done:
	free(gameCode);
	free(rev);
	free(crc);
	return ok;
}

/* ------------------------------------------------------------------------- */
/* Loading and freeing                                                       */
/* ------------------------------------------------------------------------- */

static void free_program(GLProgram* program)
{
	size_t i;

	free(program->engineName);
	free(program->variant);
	free(program->name);
	for (i = 0; i < program->numVoicegroups; i++)
		free(program->voicegroups[i].name);
	free(program->voicegroups);
	for (i = 0; i < program->numSongs; i++)
		free(program->songs[i].name);
	free(program->songs);
	for (i = 0; i < program->numMods; i++)
		free(program->mods[i].name);
	free(program->mods);
	for (i = 0; i < program->numSamples; i++)
	{
		free(program->samples[i].codec);
		free(program->samples[i].name);
	}
	free(program->samples);
}

static void free_rom(GLRom* rom)
{
	size_t p;
	size_t i;

	for (p = 0; p < rom->numParts; p++)
	{
		GLPart* part = &rom->parts[p];

		free(part->name);
		for (i = 0; i < part->numUnpacks; i++)
			free(part->unpacks[i].codecName);
		free(part->unpacks);
		for (i = 0; i < part->numPrograms; i++)
			free_program(&part->programs[i]);
		free(part->programs);
	}
	free(rom->parts);
	free(rom->name);
	free(rom->notes);
}

void gamelist_free(GameList* list)
{
	size_t i;

	if (list == NULL)
		return;
	for (i = 0; i < list->numRoms; i++)
		free_rom(&list->roms[i]);
	free(list->roms);
	free(list);
}

GameList* gamelist_load(const char* path, int verbose)
{
	FILE* file;
	struct xml_document* document;
	struct xml_node* root;
	GameList* list;
	const char* version;
	size_t i;
	size_t j;
	int ok = 0;

	listPath = path;
	listVerbose = verbose;

	file = fopen(path, "rb");
	if (file == NULL)
	{
		printf("ERROR: Unable to open game list %s!\n", path);
		return NULL;
	}
	document = xml_open_document(file);
	fclose(file);
	if (document == NULL)
	{
		printf("ERROR: %s is not valid XML: %s\n", path, xml_last_error());
		return NULL;
	}

	list = (GameList*)calloc(1, sizeof(GameList));
	if (list == NULL)
	{
		printf("ERROR: Out of memory!\n");
		xml_free_document(document);
		return NULL;
	}

	root = xml_document_root(document);
	if (strcmp(xml_node_tag(root), "roms") != 0)
	{
		load_error(root, "the root element is <%s>; expected <roms>", xml_node_tag(root));
		goto done;
	}

	version = xml_node_attribute(root, "version");
	if (version == NULL)
	{
		load_error(root, "<roms> needs a version attribute");
		goto done;
	}
	if (!parse_number(version, &list->version) || list->version != 1)
	{
		load_error(root, "format version \"%s\" is not supported (this build reads version 1)", version);
		goto done;
	}

	for (i = 0; i < xml_node_children(root); i++)
	{
		const struct xml_node* child = xml_node_child(root, i);
		GLRom* rom;

		if (strcmp(xml_node_tag(child), "rom") != 0)
		{
			load_warning(child, "unknown element <%s> in <roms> ignored", xml_node_tag(child));
			continue;
		}

		rom = (GLRom*)array_add((void**)&list->roms, &list->numRoms, sizeof(GLRom));
		if (rom == NULL)
		{
			load_error(child, "out of memory");
			goto done;
		}
		if (!parse_rom(child, rom))
			goto done;
	}

	/*The same CRC twice is a database error; matching would use the first.*/
	for (i = 0; i < list->numRoms; i++)
	{
		if (!list->roms[i].hasCrc)
			continue;
		for (j = 0; j < i; j++)
		{
			if (list->roms[j].hasCrc && list->roms[j].crc32 == list->roms[i].crc32)
			{
				printf("WARNING: %s line %lu: CRC %08lX is already used on line %lu\n", path,
					list->roms[i].line, (unsigned long)list->roms[i].crc32, list->roms[j].line);
				break;
			}
		}
	}

	ok = 1;

done:
	xml_free_document(document);
	if (!ok)
	{
		gamelist_free(list);
		return NULL;
	}
	return list;
}

/* ------------------------------------------------------------------------- */
/* Matching                                                                  */
/* ------------------------------------------------------------------------- */

const GLRom* gamelist_find(const GameList* list, uint32_t crc,
	const char* gameCode, uint32_t rev, int* matchType)
{
	const GLRom* found = NULL;
	size_t matches = 0;
	size_t i;

	*matchType = MATCH_NONE;

	for (i = 0; i < list->numRoms; i++)
	{
		const GLRom* rom = &list->roms[i];

		if (rom->hasCrc && rom->crc32 == crc)
		{
			*matchType = MATCH_CRC;
			if ((rom->hasGameCode && strcmp(rom->gameCode, gameCode) != 0) ||
				(rom->hasRev && rom->rev != rev))
			{
				rom_message("WARNING", rom, rom->line,
					"CRC matches but the database says %s rev %lu and the ROM header says %s rev %lu "
					"(database error?)", rom->hasGameCode ? rom->gameCode : "????",
					(unsigned long)rom->rev, gameCode, (unsigned long)rev);
			}
			return rom;
		}
	}

	/*Fallback: game code + revision*/
	for (i = 0; i < list->numRoms; i++)
	{
		const GLRom* rom = &list->roms[i];

		if (rom->hasGameCode && rom->hasRev && strcmp(rom->gameCode, gameCode) == 0 && rom->rev == rev)
		{
			if (found == NULL)
				found = rom;
			matches++;
		}
	}

	if (found != NULL)
	{
		*matchType = MATCH_CODE;
		printf("WARNING: No entry has CRC %08lX. Using \"%s\" (line %lu), which has the same game code "
			"and revision; this dump differs from the database (hack, bad dump or other region?)\n",
			(unsigned long)crc, found->name ? found->name : "?", found->line);
		if (matches > 1)
			printf("WARNING: %lu entries have game code %s rev %lu; using the first\n",
				(unsigned long)matches, gameCode, (unsigned long)rev);
	}
	return found;
}

/* ------------------------------------------------------------------------- */
/* Address space checks                                                      */
/* ------------------------------------------------------------------------- */

typedef struct
{
	uint32_t start;
	uint32_t length;
	const uint8_t* data;	/*bytes of the region; NULL for unpacked data*/
} Region;

/*Find the region holding [addr, addr+length). Returns NULL if none does.*/
static const Region* find_region(const Region* regions, size_t count, uint32_t addr, uint32_t length)
{
	size_t i;

	if (length == 0)
		length = 1;
	for (i = count; i-- > 0;)	/*Later regions (unpacked data) are on top*/
	{
		uint64_t start = regions[i].start;
		uint64_t end = start + regions[i].length;

		if (addr >= start && (uint64_t)addr + length <= end)
			return &regions[i];
	}
	return NULL;
}

static int check_range(const GLRom* rom, const GLPart* part, const Region* regions, size_t count,
	unsigned long line, const char* what, uint32_t addr, uint32_t length)
{
	if (find_region(regions, count, addr, length) != NULL)
		return 1;

	if (length > 1)
		rom_message("ERROR", rom, line, "%s 0x%08lX-0x%08lX is outside part %lu's address space%s", what,
			(unsigned long)addr, (unsigned long)((uint64_t)addr + length - 1), (unsigned long)part->id,
			part->type == PART_MULTIBOOT && (addr >> 24) >= 8 ? " (a multiboot client cannot see the cart)" : "");
	else
		rom_message("ERROR", rom, line, "%s 0x%08lX is outside part %lu's address space%s", what,
			(unsigned long)addr, (unsigned long)part->id,
			part->type == PART_MULTIBOOT && (addr >> 24) >= 8 ? " (a multiboot client cannot see the cart)" : "");
	return 0;
}

static int check_program(const GLRom* rom, const GLPart* part, const GLProgram* program,
	const Region* regions, size_t count)
{
	int ok = 1;
	size_t i;

	switch (program->engine)
	{
	case ENGINE_MP2K:
	{
		uint32_t stride = program->mp2kVariant == MP2K_SENNEN ? 4 : 8;
		uint64_t size = (uint64_t)program->entries * stride;

		if (size > 0xFFFFFFFFULL)
			size = 0xFFFFFFFFULL;
		ok &= check_range(rom, part, regions, count, program->line, "song table",
			program->table, (uint32_t)size);
		for (i = 0; i < program->numVoicegroups; i++)
			ok &= check_range(rom, part, regions, count, program->voicegroups[i].line, "voicegroup",
				program->voicegroups[i].addr, 12);
		break;
	}

	case ENGINE_MOD:
		for (i = 0; i < program->numMods; i++)
		{
			/*Module header up to and including the tag at +0x438*/
			ok &= check_range(rom, part, regions, count, program->mods[i].line, "module",
				program->mods[i].addr, 0x43C);
			if (program->mods[i].hasSamples)
				ok &= check_range(rom, part, regions, count, program->mods[i].line, "module samples",
					program->mods[i].samples, 1);
		}
		break;

	case ENGINE_PCM:
		for (i = 0; i < program->numSamples; i++)
			ok &= check_range(rom, part, regions, count, program->samples[i].line, "sample",
				program->samples[i].addr, program->samples[i].format == PCM_M4A ? 16 : program->samples[i].len);
		break;

	case ENGINE_MVDK:
		ok &= check_range(rom, part, regions, count, program->line, "songTable", program->songTable, 4);
		ok &= check_range(rom, part, regions, count, program->line, "sfxTable", program->sfxTable, 4);
		ok &= check_range(rom, part, regions, count, program->line, "instruments", program->instruments, 0x13C);
		break;

	case ENGINE_SMF:
		ok &= check_range(rom, part, regions, count, program->line, "song table", program->table,
			program->entries * 20);
		ok &= check_range(rom, part, regions, count, program->line, "instrument banks", program->banks,
			program->numBanks * 4);
		break;

	case ENGINE_SMA:
		ok &= check_range(rom, part, regions, count, program->line, "sound configuration", program->table, 28);
		break;

	case ENGINE_POLARIUM:
		ok &= check_range(rom, part, regions, count, program->line, "event handlers", program->table, 44);
		ok &= check_range(rom, part, regions, count, program->line, "song table", program->songTable,
			program->entries * 16);
		break;

	case ENGINE_SAKURA:
		ok &= check_range(rom, part, regions, count, program->line, "song table", program->table,
			program->entries * 52 + 8);
		ok &= check_range(rom, part, regions, count, program->line, "instrument banks", program->instruments, 12 * 512);
		ok &= check_range(rom, part, regions, count, program->line, "drum instruments", program->drumInsts, 96);
		ok &= check_range(rom, part, regions, count, program->line, "drum kits", program->drumKits, 24);
		ok &= check_range(rom, part, regions, count, program->line, "envelopes", program->volEnvs, 4);
		ok &= check_range(rom, part, regions, count, program->line, "samples", program->sampleBase,
			program->numSamples2 * 4);
		ok &= check_range(rom, part, regions, count, program->line, "waves", program->waves, 16);
		ok &= check_range(rom, part, regions, count, program->line, "noise", program->noiseTable, 36);
		break;

	case ENGINE_ALPHADREAM:
		ok &= check_range(rom, part, regions, count, program->line, "song table", program->table,
			program->entries * 4);
		if (program->sfxEntries > 0)
			ok &= check_range(rom, part, regions, count, program->line, "sfx table", program->sfxTable,
				program->sfxEntries * 4);
		ok &= check_range(rom, part, regions, count, program->line, "instruments", program->instruments, 4);
		ok &= check_range(rom, part, regions, count, program->line, "samples", program->sampleBase,
			program->numSamples2 * 4);
		break;

	case ENGINE_MUSYX:
		ok &= check_range(rom, part, regions, count, program->line, "project", program->table, 0x24);
		break;

	case ENGINE_RARE:
		ok &= check_range(rom, part, regions, count, program->line, "song table", program->table,
			program->entries * 4);
		if (program->sfxEntries > 0)
			ok &= check_range(rom, part, regions, count, program->line, "sfx table", program->sfxTable,
				program->sfxEntries * 4);
		break;

	case ENGINE_KCEO:
		ok &= check_range(rom, part, regions, count, program->line, "song table", program->table,
			program->entries * 32);
		ok &= check_range(rom, part, regions, count, program->line, "sample banks", program->banks,
			program->numBanks * 4);
		ok &= check_range(rom, part, regions, count, program->line, "samples", program->sampleBase, 16);
		if (program->waves != 0)
			ok &= check_range(rom, part, regions, count, program->line, "waves", program->waves, 256);
		if (program->numSceneSamples > 0)
		{
			uint32_t i;
			ok &= check_range(rom, part, regions, count, program->line, "scene sample lists", program->sceneLists,
				program->numSceneSamples * 4);
			ok &= check_range(rom, part, regions, count, program->line, "scene sample list sizes", program->sceneSizes,
				program->numSceneSamples * 4);
			for (i = 0; i < program->numSceneSamples; i++)
				ok &= check_range(rom, part, regions, count, program->line, "scene samples", program->sceneSamples[i], 16);
		}
		break;

	default:
		break;
	}

	return ok;
}

/*Check an <unpack> step and add its destination to the address space.
  Returns 0 on error.*/
static int check_unpack(const GLRom* rom, const GLPart* part, const GLUnpack* unpack,
	Region* regions, size_t* count)
{
	const Region* source;
	uint32_t unpackedSize = 0;
	int haveSize = 0;

	if (unpack->codec == CODEC_NONE)
	{
		rom_message("WARNING", rom, unpack->line, "unknown codec \"%s\"; unpack step skipped",
			unpack->codecName ? unpack->codecName : "");
		return 1;
	}

	source = find_region(regions, *count, unpack->src, 4);
	if (source == NULL)
		return check_range(rom, part, regions, *count, unpack->line, "unpack source", unpack->src, 4);

	if (source->data == NULL)
	{
		/*Source is itself unpacked data, which is not decoded at this stage*/
		if (!unpack->hasSize)
		{
			rom_message("ERROR", rom, unpack->line, "the source is unpacked data, so its header "
				"cannot be read yet; give a size attribute");
			return 0;
		}
	}
	else if (unpack->codec != CODEC_CUSTOM)
	{
		const uint8_t* header = source->data + (unpack->src - source->start);
		uint8_t type = header[0];
		int match;

		switch (unpack->codec)
		{
		case CODEC_LZ77:	match = type == 0x10; break;
		case CODEC_HUFF:	match = type == 0x24 || type == 0x28; break;
		case CODEC_RLE:		match = type == 0x30; break;
		case CODEC_DIFF8:	match = type == 0x81; break;
		case CODEC_DIFF16:	match = type == 0x82; break;
		default:			match = 1; break;
		}

		if (!match)
		{
			rom_message("ERROR", rom, unpack->line, "header byte 0x%02X at 0x%08lX does not match "
				"codec \"%s\"", type, (unsigned long)unpack->src, unpack->codecName);
			return 0;
		}

		unpackedSize = (uint32_t)header[1] | ((uint32_t)header[2] << 8) | ((uint32_t)header[3] << 16);
		haveSize = 1;
		if (unpackedSize == 0)
		{
			rom_message("ERROR", rom, unpack->line, "the codec header at 0x%08lX gives an unpacked size of 0",
				(unsigned long)unpack->src);
			return 0;
		}
		if (unpack->hasSize && unpack->size != unpackedSize)
		{
			rom_message("ERROR", rom, unpack->line, "size=0x%lX but the codec header says 0x%lX",
				(unsigned long)unpack->size, (unsigned long)unpackedSize);
			return 0;
		}
	}

	if (!haveSize)
	{
		if (!unpack->hasSize)
		{
			rom_message("ERROR", rom, unpack->line, "a custom codec has no standard header; give a size attribute");
			return 0;
		}
		unpackedSize = unpack->size;
	}

	if ((uint64_t)unpack->dest + unpackedSize > 0x100000000ULL)
	{
		rom_message("ERROR", rom, unpack->line, "unpacked data at 0x%08lX runs past the end of memory",
			(unsigned long)unpack->dest);
		return 0;
	}

	regions[*count].start = unpack->dest;
	regions[*count].length = unpackedSize;
	regions[*count].data = NULL;
	(*count)++;
	return 1;
}

int gamelist_check_rom(const GLRom* rom, const uint8_t* romData, uint32_t romSize)
{
	int ok = 1;
	size_t p;
	size_t i;

	if (rom->incomplete)
	{
		rom_message("WARNING", rom, rom->line, "entry is marked incomplete; skipped");
		return 0;
	}

	for (p = 0; p < rom->numParts; p++)
	{
		const GLPart* part = &rom->parts[p];
		Region* regions;
		size_t count = 0;
		int partOk = 1;

		if (part->incomplete)
		{
			rom_message("WARNING", rom, part->line, "part %lu is marked incomplete; skipped",
				(unsigned long)part->id);
			continue;
		}

		regions = (Region*)malloc((3 + part->numUnpacks) * sizeof(Region));
		if (regions == NULL)
		{
			printf("ERROR: Out of memory!\n");
			return 0;
		}

		/*Map the part's image*/
		if (part->type == PART_CART)
		{
			uint32_t length = romSize > 0x02000000 ? 0x02000000 : romSize;

			for (i = 0; i < 3; i++)
			{
				regions[count].start = 0x08000000 + (uint32_t)i * 0x02000000;
				regions[count].length = length;
				regions[count].data = romData;
				count++;
			}
		}
		else
		{
			uint32_t length;

			if (part->fileOfs >= romSize)
			{
				rom_message("ERROR", rom, part->line, "fileOfs 0x%lX is past the end of the ROM (0x%lX bytes)",
					(unsigned long)part->fileOfs, (unsigned long)romSize);
				free(regions);
				ok = 0;
				continue;
			}
			length = romSize - part->fileOfs;
			if (length > part->size)
				length = part->size;
			if ((uint64_t)part->load + length > 0x100000000ULL)
			{
				rom_message("ERROR", rom, part->line, "multiboot image at 0x%08lX runs past the end of memory",
					(unsigned long)part->load);
				free(regions);
				ok = 0;
				continue;
			}
			regions[count].start = part->load;
			regions[count].length = length;
			regions[count].data = romData + part->fileOfs;
			count++;
		}

		/*Unpack steps, in document order*/
		for (i = 0; i < part->numUnpacks; i++)
			partOk &= check_unpack(rom, part, &part->unpacks[i], regions, &count);

		/*Programs*/
		for (i = 0; i < part->numPrograms; i++)
		{
			const GLProgram* program = &part->programs[i];

			if (program->skip != SKIP_NONE)
			{
				rom_message("WARNING", rom, program->line, "part %lu program %lu (%s): %s; skipped",
					(unsigned long)part->id, (unsigned long)program->id,
					program->engineName ? program->engineName : "no engine",
					gamelist_skip_reason(program->skip));
				continue;
			}
			partOk &= check_program(rom, part, program, regions, count);
		}

		free(regions);
		if (!partOk)
			ok = 0;
	}

	return ok;
}

/* ------------------------------------------------------------------------- */
/* Printing                                                                  */
/* ------------------------------------------------------------------------- */

void gamelist_print_rom(const GLRom* rom)
{
	size_t p;
	size_t i;
	size_t j;

	printf("Game: %s\n", rom->name ? rom->name : "(no name)");
	printf("  Game code %s, rev %lu, CRC32 %08lX%s\n", rom->hasGameCode ? rom->gameCode : "????",
		(unsigned long)rom->rev, (unsigned long)rom->crc32, rom->incomplete ? " [incomplete]" : "");
	if (rom->notes != NULL)
		printf("  Notes: %s\n", rom->notes);

	for (p = 0; p < rom->numParts; p++)
	{
		const GLPart* part = &rom->parts[p];

		printf("  Part %lu", (unsigned long)part->id);
		if (part->name != NULL)
			printf(" \"%s\"", part->name);
		if (part->type == PART_MULTIBOOT)
			printf(": multiboot, file 0x%lX -> 0x%08lX (up to 0x%lX bytes)", (unsigned long)part->fileOfs,
				(unsigned long)part->load, (unsigned long)part->size);
		else
			printf(": cart");
		printf("%s\n", part->incomplete ? " [incomplete]" : "");

		for (i = 0; i < part->numUnpacks; i++)
		{
			const GLUnpack* unpack = &part->unpacks[i];

			printf("    Unpack %s: 0x%08lX -> 0x%08lX", unpack->codecName ? unpack->codecName : "?",
				(unsigned long)unpack->src, (unsigned long)unpack->dest);
			if (unpack->hasSize)
				printf(" (0x%lX bytes)", (unsigned long)unpack->size);
			printf("\n");
		}

		for (i = 0; i < part->numPrograms; i++)
		{
			const GLProgram* program = &part->programs[i];

			printf("    Program %lu: %s", (unsigned long)program->id,
				program->engineName ? program->engineName : "(no engine)");
			if (program->variant != NULL)
				printf(" (%s)", program->variant);
			if (program->name != NULL)
				printf(" \"%s\"", program->name);

			if (program->skip != SKIP_NONE)
			{
				printf(" - skipped: %s\n", gamelist_skip_reason(program->skip));
				continue;
			}

			switch (program->engine)
			{
			case ENGINE_MP2K:
				printf(", song table 0x%08lX, %lu entries", (unsigned long)program->table,
					(unsigned long)program->entries);
				if (program->sampleFlags & MP2K_SAMPLES_GS_SYNTH)
					printf(", gs-synth");
				if (program->sampleFlags & MP2K_SAMPLES_DPCM)
					printf(", dpcm");
				printf("\n");
				for (j = 0; j < program->numVoicegroups; j++)
					printf("      Extra voicegroup 0x%08lX%s%s\n", (unsigned long)program->voicegroups[j].addr,
						program->voicegroups[j].name ? " " : "",
						program->voicegroups[j].name ? program->voicegroups[j].name : "");
				for (j = 0; j < program->numSongs; j++)
					printf("      Song %lu: %s\n", (unsigned long)program->songs[j].index,
						program->songs[j].name ? program->songs[j].name : "");
				break;

			case ENGINE_MOD:
				printf(", %lu module(s)\n", (unsigned long)program->numMods);
				for (j = 0; j < program->numMods; j++)
				{
					const GLMod* mod = &program->mods[j];

					printf("      Module 0x%08lX", (unsigned long)mod->addr);
					if (mod->name != NULL)
						printf(" \"%s\"", mod->name);
					if (mod->hasChannels)
						printf(", %lu channels", (unsigned long)mod->channels);
					if (mod->hasSamples)
						printf(", samples at 0x%08lX", (unsigned long)mod->samples);
					printf("\n");
				}
				break;

			case ENGINE_PCM:
				printf(", %lu sample(s)\n", (unsigned long)program->numSamples);
				for (j = 0; j < program->numSamples; j++)
				{
					const GLSample* sample = &program->samples[j];
					static const char* formats[] = { "s8", "u8", "adpcm", "m4a" };

					printf("      Sample 0x%08lX, 0x%lX bytes, %lu Hz, %s",
						(unsigned long)sample->addr, (unsigned long)sample->len, (unsigned long)sample->rate,
						sample->format >= 0 ? formats[sample->format] : "?");
					if (sample->codec != NULL)
						printf(" (%s)", sample->codec);
					if (sample->hasLoop)
						printf(", loop %lu-%lu", (unsigned long)sample->loopStart, (unsigned long)sample->loopEnd);
					if (sample->name != NULL)
						printf(" \"%s\"", sample->name);
					printf("\n");
				}
				break;

			case ENGINE_MVDK:
				printf(", songs 0x%08lX, SFX 0x%08lX, instruments 0x%08lX\n", (unsigned long)program->songTable,
					(unsigned long)program->sfxTable, (unsigned long)program->instruments);
				break;

			case ENGINE_SMF:
				printf(", song table 0x%08lX, %lu entries, %lu instrument bank(s) at 0x%08lX\n",
					(unsigned long)program->table, (unsigned long)program->entries, (unsigned long)program->numBanks,
					(unsigned long)program->banks);
				break;

			case ENGINE_SMA:
				printf(", sound configuration 0x%08lX%s\n", (unsigned long)program->table,
					program->smaVersion == 1 ? " (SMA2 build)" : "");
				break;

			case ENGINE_POLARIUM:
				printf(", event handlers 0x%08lX, song table 0x%08lX, %lu entries%s\n", (unsigned long)program->table,
					(unsigned long)program->songTable, (unsigned long)program->entries,
					program->polariumVersion == 2 ? " (Digidrive build)" : "");
				break;

			case ENGINE_SAKURA:
				printf(", song table 0x%08lX, %lu entries, instruments 0x%08lX, %lu samples at 0x%08lX\n",
					(unsigned long)program->table, (unsigned long)program->entries,
					(unsigned long)program->instruments, (unsigned long)program->numSamples2,
					(unsigned long)program->sampleBase);
				break;

			case ENGINE_ALPHADREAM:
				printf(", song table 0x%08lX, %lu entries, SFX table 0x%08lX, %lu entries, instruments 0x%08lX, %lu samples at 0x%08lX%s\n",
					(unsigned long)program->table, (unsigned long)program->entries, (unsigned long)program->sfxTable,
					(unsigned long)program->sfxEntries, (unsigned long)program->instruments,
					(unsigned long)program->numSamples2, (unsigned long)program->sampleBase,
					program->alphaDrmVersion == 1 ? " (rev A)" : program->alphaDrmVersion == 2 ? " (rev B)" : "");
				break;

			case ENGINE_MUSYX:
				printf(", project 0x%08lX\n", (unsigned long)program->table);
				break;

			case ENGINE_GAX:
				printf(", songs found by scanning\n");
				break;

			case ENGINE_KRAWALL:
				printf(", modules found by scanning\n");
				break;

			case ENGINE_GBAMODPLAY:
				printf(", modules found by scanning\n");
				break;

			case ENGINE_ENGINESOFT:
				printf(", banks found by scanning\n");
				break;

			case ENGINE_RADRIVER:
				printf(", banks and streams found by scanning\n");
				break;

			case ENGINE_KHSTREAM:
				printf(", stream 0x%08lX, decoder 0x%08lX, %lu Hz\n", (unsigned long)program->table,
					(unsigned long)program->decoder, (unsigned long)program->rate);
				break;

			case ENGINE_RARE:
				printf(", song table 0x%08lX, %lu entries, SFX table 0x%08lX, %lu entries%s\n",
					(unsigned long)program->table, (unsigned long)program->entries, (unsigned long)program->sfxTable,
					(unsigned long)program->sfxEntries, program->rareVersion == 1 ? " (old build)" : "");
				break;

			case ENGINE_KCEO:
				printf(", song table 0x%08lX, %lu entries, %lu sample bank(s) at 0x%08lX, samples 0x%08lX",
					(unsigned long)program->table, (unsigned long)program->entries, (unsigned long)program->numBanks,
					(unsigned long)program->banks, (unsigned long)program->sampleBase);
				if (program->waves != 0)
					printf(", waves 0x%08lX", (unsigned long)program->waves);
				if (program->numSceneSamples > 0)
					printf(", %lu song sample sets", (unsigned long)program->numSceneSamples);
				printf("\n");
				break;

			default:
				printf("\n");
				break;
			}
		}
	}
}
