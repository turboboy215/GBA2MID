/* Minimal read-only XML DOM parser - self-contained replacement for XML-C */
#include "XML.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XML_MAX_DEPTH 128

struct xml_string
{
    uint8_t *data;
    size_t length;
    size_t capacity;
};

struct xml_attribute
{
    struct xml_string name;
    struct xml_string value;
};

struct xml_node
{
    struct xml_string name;
    struct xml_string content;
    struct xml_node **children;
    size_t child_count;
    size_t child_capacity;
    struct xml_attribute *attributes;
    size_t attribute_count;
    size_t attribute_capacity;
    unsigned long line;
};

struct xml_document
{
    struct xml_node *root;
};

struct xml_parser
{
    const uint8_t *pos;
    const uint8_t *end;
    struct xml_node *root;
    struct xml_node *stack[XML_MAX_DEPTH];
    int depth;
    const uint8_t *line_pos;   /* position line_number was counted up to */
    unsigned long line_number;
};

static char xml_error_text[256] = "";

static void xp_error(struct xml_parser *xp, const uint8_t *pos,
                     const char *message);

/* ------------------------------------------------------------------------- */
/* Strings                                                                   */
/* ------------------------------------------------------------------------- */

static int xs_reserve(struct xml_string *s, size_t need)
{
    uint8_t *data;
    size_t capacity;

    if (need + 1 <= s->capacity)
        return 1;

    capacity = s->capacity ? s->capacity : 32;
    while (capacity < need + 1)
    {
        if (capacity > ((size_t)-1) / 2)
            return 0;
        capacity *= 2;
    }

    data = (uint8_t *)realloc(s->data, capacity);
    if (data == 0)
        return 0;

    s->data = data;
    s->capacity = capacity;
    return 1;
}

static int xs_append(struct xml_string *s, const uint8_t *data, size_t length)
{
    if (length == 0)
        return 1;
    if (!xs_reserve(s, s->length + length))
        return 0;
    memcpy(s->data + s->length, data, length);
    s->length += length;
    s->data[s->length] = 0;
    return 1;
}

static int xs_append_char(struct xml_string *s, uint8_t c)
{
    return xs_append(s, &c, 1);
}

static int xs_set(struct xml_string *s, const uint8_t *data, size_t length)
{
    s->length = 0;
    return xs_append(s, data, length);
}

static void xs_free(struct xml_string *s)
{
    free(s->data);
    s->data = 0;
    s->length = 0;
    s->capacity = 0;
}

/* ------------------------------------------------------------------------- */
/* Nodes                                                                     */
/* ------------------------------------------------------------------------- */

static struct xml_node *xn_new(void)
{
    return (struct xml_node *)calloc(1, sizeof(struct xml_node));
}

static void xn_free(struct xml_node *node)
{
    size_t i;

    if (node == 0)
        return;

    for (i = 0; i < node->child_count; i++)
        xn_free(node->children[i]);

    for (i = 0; i < node->attribute_count; i++)
    {
        xs_free(&node->attributes[i].name);
        xs_free(&node->attributes[i].value);
    }
    free(node->attributes);
    free(node->children);
    xs_free(&node->name);
    xs_free(&node->content);
    free(node);
}

static int xn_add_child(struct xml_node *parent, struct xml_node *child)
{
    struct xml_node **children;
    size_t capacity;

    if (parent->child_count == parent->child_capacity)
    {
        capacity = parent->child_capacity ? parent->child_capacity * 2 : 8;
        children = (struct xml_node **)realloc(
            parent->children, capacity * sizeof(struct xml_node *));
        if (children == 0)
            return 0;
        parent->children = children;
        parent->child_capacity = capacity;
    }

    parent->children[parent->child_count++] = child;
    return 1;
}

static struct xml_attribute *xn_add_attribute(struct xml_node *node)
{
    struct xml_attribute *attributes;
    size_t capacity;

    if (node->attribute_count == node->attribute_capacity)
    {
        capacity = node->attribute_capacity ? node->attribute_capacity * 2 : 4;
        attributes = (struct xml_attribute *)realloc(
            node->attributes, capacity * sizeof(struct xml_attribute));
        if (attributes == 0)
            return 0;
        node->attributes = attributes;
        node->attribute_capacity = capacity;
    }

    memset(&node->attributes[node->attribute_count], 0,
           sizeof(struct xml_attribute));
    return &node->attributes[node->attribute_count++];
}

/* ------------------------------------------------------------------------- */
/* Parser helpers                                                            */
/* ------------------------------------------------------------------------- */

static int xp_isname(uint8_t c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
           c == ':';
}

static const uint8_t *xp_find(const uint8_t *pos, const uint8_t *end,
                              const char *needle)
{
    size_t length;
    const uint8_t *hit;

    length = strlen(needle);
    if (length == 0)
        return pos;

    while ((size_t)(end - pos) >= length)
    {
        hit = (const uint8_t *)memchr(pos, needle[0], (size_t)(end - pos));
        if (hit == 0)
            return 0;
        if ((size_t)(end - hit) >= length &&
            memcmp(hit, needle, length) == 0)
            return hit;
        pos = hit + 1;
    }
    return 0;
}

static const uint8_t *xp_name_end(const uint8_t *pos, const uint8_t *end)
{
    while (pos < end && xp_isname(*pos))
        pos++;
    return pos;
}

static const uint8_t *xp_skip_doctype(const uint8_t *pos, const uint8_t *end)
{
    int bracket = 0;

    while (pos < end)
    {
        if (*pos == '[')
            bracket++;
        else if (*pos == ']')
        {
            if (bracket > 0)
                bracket--;
        }
        else if (*pos == '>' && bracket == 0)
            return pos + 1;
        pos++;
    }
    return end;
}

static int xp_append_utf8(struct xml_string *out, unsigned long codepoint)
{
    uint8_t bytes[4];
    size_t length;

    if (codepoint == 0 || codepoint > 0x10FFFFUL)
        return 1;

    if (codepoint < 0x80UL)
    {
        bytes[0] = (uint8_t)codepoint;
        length = 1;
    }
    else if (codepoint < 0x800UL)
    {
        bytes[0] = (uint8_t)(0xC0UL | (codepoint >> 6));
        bytes[1] = (uint8_t)(0x80UL | (codepoint & 0x3FUL));
        length = 2;
    }
    else if (codepoint < 0x10000UL)
    {
        bytes[0] = (uint8_t)(0xE0UL | (codepoint >> 12));
        bytes[1] = (uint8_t)(0x80UL | ((codepoint >> 6) & 0x3FUL));
        bytes[2] = (uint8_t)(0x80UL | (codepoint & 0x3FUL));
        length = 3;
    }
    else
    {
        bytes[0] = (uint8_t)(0xF0UL | (codepoint >> 18));
        bytes[1] = (uint8_t)(0x80UL | ((codepoint >> 12) & 0x3FUL));
        bytes[2] = (uint8_t)(0x80UL | ((codepoint >> 6) & 0x3FUL));
        bytes[3] = (uint8_t)(0x80UL | (codepoint & 0x3FUL));
        length = 4;
    }

    return xs_append(out, bytes, length);
}

static int xp_append_entity(struct xml_string *out, const uint8_t *start,
                            const uint8_t *semi)
{
    size_t length;
    unsigned long codepoint;
    int ok;
    const uint8_t *p;

    length = (size_t)(semi - start);

    if (length == 3 && memcmp(start, "amp", 3) == 0)
        return xs_append_char(out, '&');
    if (length == 2 && memcmp(start, "lt", 2) == 0)
        return xs_append_char(out, '<');
    if (length == 2 && memcmp(start, "gt", 2) == 0)
        return xs_append_char(out, '>');
    if (length == 4 && memcmp(start, "quot", 4) == 0)
        return xs_append_char(out, '"');
    if (length == 4 && memcmp(start, "apos", 4) == 0)
        return xs_append_char(out, '\'');

    if (*start == '#')
    {
        codepoint = 0;
        ok = 1;
        p = start + 1;

        if (p < semi && (*p == 'x' || *p == 'X'))
        {
            p++;
            if (p == semi)
                ok = 0;
            for (; ok && p < semi; p++)
            {
                int digit;
                if (*p >= '0' && *p <= '9')
                    digit = *p - '0';
                else if (*p >= 'a' && *p <= 'f')
                    digit = *p - 'a' + 10;
                else if (*p >= 'A' && *p <= 'F')
                    digit = *p - 'A' + 10;
                else
                {
                    ok = 0;
                    break;
                }
                codepoint = codepoint * 16UL + (unsigned long)digit;
                if (codepoint > 0x10FFFFUL)
                    ok = 0;
            }
        }
        else
        {
            if (p == semi)
                ok = 0;
            for (; ok && p < semi; p++)
            {
                if (*p < '0' || *p > '9')
                {
                    ok = 0;
                    break;
                }
                codepoint = codepoint * 10UL + (unsigned long)(*p - '0');
                if (codepoint > 0x10FFFFUL)
                    ok = 0;
            }
        }

        if (ok)
            return xp_append_utf8(out, codepoint);
    }

    /* Unknown or malformed reference: keep it verbatim. */
    return xs_append(out, start - 1, length + 1);
}

static int xp_append_text(struct xml_string *out, const uint8_t *pos,
                          const uint8_t *end)
{
    const uint8_t *amp;
    const uint8_t *semi;

    while (pos < end)
    {
        amp = (const uint8_t *)memchr(pos, '&', (size_t)(end - pos));
        if (amp == 0)
            return xs_append(out, pos, (size_t)(end - pos));

        if (amp > pos && !xs_append(out, pos, (size_t)(amp - pos)))
            return 0;

        semi = (const uint8_t *)memchr(amp + 1, ';',
                                       (size_t)(end - (amp + 1)));
        if (semi == 0 || (size_t)(semi - amp) > 12)
        {
            if (!xs_append_char(out, '&'))
                return 0;
            pos = amp + 1;
            continue;
        }

        if (!xp_append_entity(out, amp + 1, semi))
            return 0;
        pos = semi + 1;
    }

    return 1;
}

/* ------------------------------------------------------------------------- */
/* Document parser                                                           */
/* ------------------------------------------------------------------------- */

static unsigned long xp_line(struct xml_parser *xp, const uint8_t *pos)
{
    /* The parser only moves forward, so count newlines incrementally. */
    while (xp->line_pos < pos)
    {
        if (*xp->line_pos == '\n')
            xp->line_number++;
        xp->line_pos++;
    }
    return xp->line_number;
}

static void xp_error(struct xml_parser *xp, const uint8_t *pos,
                     const char *message)
{
    snprintf(xml_error_text, sizeof(xml_error_text), "line %lu: %s",
             xp_line(xp, pos), message);
}

static int xp_isspace(uint8_t c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static const uint8_t *xp_skip_space(const uint8_t *pos, const uint8_t *end)
{
    while (pos < end && xp_isspace(*pos))
        pos++;
    return pos;
}

static int xp_only_space(const uint8_t *pos, const uint8_t *end)
{
    return xp_skip_space(pos, end) == end;
}

/*
 * Parse the attributes of a start tag. On entry pos is just past the tag
 * name; on success *out is just past the closing '>' and *self_closing tells
 * whether the tag ended with "/>".
 */
static int xp_parse_attributes(struct xml_parser *xp, struct xml_node *node,
                               const uint8_t *pos, const uint8_t **out,
                               int *self_closing)
{
    const uint8_t *end = xp->end;
    const uint8_t *name_start;
    const uint8_t *name_end;
    const uint8_t *value_start;
    struct xml_attribute *attribute;
    uint8_t quote;
    size_t i;

    *self_closing = 0;

    for (;;)
    {
        const uint8_t *before = pos;

        pos = xp_skip_space(pos, end);
        if (pos >= end)
        {
            xp_error(xp, pos, "unexpected end of file inside a tag");
            return 0;
        }

        if (*pos == '>')
        {
            *out = pos + 1;
            return 1;
        }

        if (*pos == '/')
        {
            if (pos + 1 < end && pos[1] == '>')
            {
                *self_closing = 1;
                *out = pos + 2;
                return 1;
            }
            xp_error(xp, pos, "'/' not followed by '>' in a tag");
            return 0;
        }

        if (before == pos)
        {
            xp_error(xp, pos, "attributes must be separated by whitespace");
            return 0;
        }

        name_start = pos;
        name_end = xp_name_end(name_start, end);
        if (name_end == name_start)
        {
            xp_error(xp, pos, "invalid character in a tag");
            return 0;
        }

        pos = xp_skip_space(name_end, end);
        if (pos >= end || *pos != '=')
        {
            xp_error(xp, pos, "attribute without '=' and a value");
            return 0;
        }
        pos = xp_skip_space(pos + 1, end);
        if (pos >= end || (*pos != '"' && *pos != '\''))
        {
            xp_error(xp, pos, "attribute value is not quoted");
            return 0;
        }

        quote = *pos++;
        value_start = pos;
        while (pos < end && *pos != quote)
        {
            if (*pos == '<')
            {
                xp_error(xp, pos, "'<' inside an attribute value");
                return 0;
            }
            pos++;
        }
        if (pos >= end)
        {
            xp_error(xp, value_start, "unterminated attribute value");
            return 0;
        }

        for (i = 0; i < node->attribute_count; i++)
        {
            if (node->attributes[i].name.length ==
                    (size_t)(name_end - name_start) &&
                memcmp(node->attributes[i].name.data, name_start,
                       (size_t)(name_end - name_start)) == 0)
            {
                xp_error(xp, name_start, "duplicate attribute");
                return 0;
            }
        }

        attribute = xn_add_attribute(node);
        if (attribute == 0 ||
            !xs_set(&attribute->name, name_start,
                    (size_t)(name_end - name_start)) ||
            !xs_reserve(&attribute->value, 0) ||
            !xp_append_text(&attribute->value, value_start, pos))
        {
            xp_error(xp, pos, "out of memory");
            return 0;
        }
        attribute->value.data[attribute->value.length] = 0;

        pos++; /* closing quote */
    }
}

static int xp_parse(struct xml_parser *xp)
{
    const uint8_t *pos;
    const uint8_t *end;
    const uint8_t *hit;
    const uint8_t *name_start;
    const uint8_t *name_end;
    struct xml_node *node;
    struct xml_node *open;
    int self_closing;

    pos = xp->pos;
    end = xp->end;

    while (pos < end)
    {
        if (*pos != '<')
        {
            hit = (const uint8_t *)memchr(pos, '<', (size_t)(end - pos));
            if (hit == 0)
                hit = end;
            if (xp->depth > 0)
            {
                if (!xp_append_text(&xp->stack[xp->depth - 1]->content, pos,
                                    hit))
                {
                    xp_error(xp, pos, "out of memory");
                    return 0;
                }
            }
            else if (!xp_only_space(pos, hit))
            {
                xp_error(xp, xp_skip_space(pos, hit),
                         "text outside the root element");
                return 0;
            }
            pos = hit;
            continue;
        }

        if (pos + 1 >= end)
        {
            xp_error(xp, pos, "unexpected end of file after '<'");
            return 0;
        }

        if (pos[1] == '?')
        {
            hit = xp_find(pos + 2, end, "?>");
            if (hit == 0)
            {
                xp_error(xp, pos, "unterminated processing instruction");
                return 0;
            }
            pos = hit + 2;
            continue;
        }

        if (pos[1] == '!')
        {
            if ((size_t)(end - pos) >= 4 && memcmp(pos + 2, "--", 2) == 0)
            {
                hit = xp_find(pos + 4, end, "-->");
                if (hit == 0)
                {
                    xp_error(xp, pos, "unterminated comment");
                    return 0;
                }
                pos = hit + 3;
                continue;
            }
            if ((size_t)(end - pos) >= 9 &&
                memcmp(pos + 2, "[CDATA[", 7) == 0)
            {
                hit = xp_find(pos + 9, end, "]]>");
                if (hit == 0)
                {
                    xp_error(xp, pos, "unterminated CDATA section");
                    return 0;
                }
                if (xp->depth == 0)
                {
                    xp_error(xp, pos, "CDATA outside the root element");
                    return 0;
                }
                if (!xs_append(&xp->stack[xp->depth - 1]->content, pos + 9,
                               (size_t)(hit - (pos + 9))))
                {
                    xp_error(xp, pos, "out of memory");
                    return 0;
                }
                pos = hit + 3;
                continue;
            }
            pos = xp_skip_doctype(pos + 2, end);
            continue;
        }

        if (pos[1] == '/')
        {
            name_start = pos + 2;
            name_end = xp_name_end(name_start, end);
            if (xp->depth == 0)
            {
                xp_error(xp, pos, "closing tag without a matching start tag");
                return 0;
            }
            open = xp->stack[xp->depth - 1];
            if (open->name.length != (size_t)(name_end - name_start) ||
                memcmp(open->name.data, name_start, open->name.length) != 0)
            {
                char message[160];
                snprintf(message, sizeof(message),
                         "closing tag does not match <%.60s> (opened on "
                         "line %lu)",
                         (const char *)open->name.data, open->line);
                xp_error(xp, pos, message);
                return 0;
            }
            pos = xp_skip_space(name_end, end);
            if (pos >= end || *pos != '>')
            {
                xp_error(xp, pos, "malformed closing tag");
                return 0;
            }
            pos++;
            xp->depth--;
            continue;
        }

        name_start = pos + 1;
        name_end = xp_name_end(name_start, end);
        if (name_end == name_start)
        {
            xp_error(xp, pos, "'<' not followed by a tag name (use &lt;)");
            return 0;
        }

        if (xp->depth == 0 && xp->root != 0)
        {
            xp_error(xp, pos,
                     "more than one root element (the whole list must be "
                     "inside one element, e.g. <roms>)");
            return 0;
        }

        node = xn_new();
        if (node == 0 || !xs_set(&node->name, name_start,
                                 (size_t)(name_end - name_start)))
        {
            xn_free(node);
            xp_error(xp, pos, "out of memory");
            return 0;
        }
        node->line = xp_line(xp, pos);

        if (!xp_parse_attributes(xp, node, name_end, &pos, &self_closing))
        {
            xn_free(node);
            return 0;
        }

        if (xp->depth > 0)
        {
            if (!xn_add_child(xp->stack[xp->depth - 1], node))
            {
                xn_free(node);
                xp_error(xp, pos, "out of memory");
                return 0;
            }
        }
        else
            xp->root = node;

        if (!self_closing)
        {
            if (xp->depth >= XML_MAX_DEPTH)
            {
                xp_error(xp, pos, "elements nested too deeply");
                return 0;
            }
            xp->stack[xp->depth++] = node;
        }
    }

    if (xp->depth > 0)
    {
        char message[160];
        open = xp->stack[xp->depth - 1];
        snprintf(message, sizeof(message),
                 "end of file before </%.60s> (opened on line %lu)",
                 (const char *)open->name.data, open->line);
        xp_error(xp, end, message);
        return 0;
    }
    if (xp->root == 0)
    {
        xp_error(xp, end, "no root element");
        return 0;
    }
    return 1;
}

static char *xp_read_file(FILE *file, size_t *length)
{
    size_t capacity = 65536;
    size_t used = 0;
    char *buffer = (char *)malloc(capacity + 1);
    char *grown;

    if (buffer == 0)
        return 0;

    for (;;)
    {
        size_t got;

        if (used == capacity)
        {
            if (capacity > ((size_t)-1) / 2)
            {
                free(buffer);
                return 0;
            }
            capacity *= 2;
            grown = (char *)realloc(buffer, capacity + 1);
            if (grown == 0)
            {
                free(buffer);
                return 0;
            }
            buffer = grown;
        }

        got = fread(buffer + used, 1, capacity - used, file);
        used += got;
        if (got == 0)
            break;
    }

    if (ferror(file))
    {
        free(buffer);
        return 0;
    }

    buffer[used] = 0;
    *length = used;
    return buffer;
}

struct xml_document *xml_open_document(FILE *file)
{
    struct xml_document *document;
    struct xml_parser parser;
    char *buffer;
    size_t length;
    size_t skip;

    xml_error_text[0] = 0;

    if (file == 0)
    {
        snprintf(xml_error_text, sizeof(xml_error_text), "no file");
        return 0;
    }

    buffer = xp_read_file(file, &length);
    if (buffer == 0)
    {
        snprintf(xml_error_text, sizeof(xml_error_text),
                 "could not read the file");
        return 0;
    }

    document = (struct xml_document *)calloc(1, sizeof(struct xml_document));
    if (document == 0)
    {
        snprintf(xml_error_text, sizeof(xml_error_text), "out of memory");
        free(buffer);
        return 0;
    }

    memset(&parser, 0, sizeof(parser));
    parser.pos = (const uint8_t *)buffer;
    parser.end = (const uint8_t *)buffer + length;

    skip = 0;
    if (length >= 3 && parser.pos[0] == 0xEF && parser.pos[1] == 0xBB &&
        parser.pos[2] == 0xBF)
        skip = 3;
    parser.pos += skip;
    parser.line_pos = parser.pos;
    parser.line_number = 1;

    if (!xp_parse(&parser))
    {
        xn_free(parser.root);
        free(buffer);
        free(document);
        return 0;
    }

    document->root = parser.root;
    free(buffer);
    return document;
}

void xml_free_document(struct xml_document *document)
{
    if (document == 0)
        return;
    xn_free(document->root);
    free(document);
}

/* ------------------------------------------------------------------------- */
/* Accessors                                                                 */
/* ------------------------------------------------------------------------- */

struct xml_node *xml_document_root(struct xml_document *document)
{
    return document ? document->root : 0;
}

size_t xml_node_children(const struct xml_node *node)
{
    return node ? node->child_count : 0;
}

struct xml_node *xml_node_child(const struct xml_node *node, size_t index)
{
    if (node == 0 || index >= node->child_count)
        return 0;
    return node->children[index];
}

struct xml_string *xml_node_name(const struct xml_node *node)
{
    return node ? (struct xml_string *)&node->name : 0;
}

struct xml_string *xml_node_content(const struct xml_node *node)
{
    return node ? (struct xml_string *)&node->content : 0;
}

size_t xml_string_length(const struct xml_string *string)
{
    return string ? string->length : 0;
}

void xml_string_copy(const struct xml_string *string, uint8_t *buffer,
                     size_t count)
{
    if (string == 0 || buffer == 0 || string->data == 0)
        return;
    if (count > string->length)
        count = string->length;
    if (count > 0)
        memcpy(buffer, string->data, count);
}

/* ------------------------------------------------------------------------- */
/* Convenience accessors                                                     */
/* ------------------------------------------------------------------------- */

const char *xml_last_error(void)
{
    return xml_error_text;
}

const char *xml_node_tag(const struct xml_node *node)
{
    if (node == 0 || node->name.data == 0)
        return "";
    return (const char *)node->name.data;
}

const char *xml_node_text(const struct xml_node *node)
{
    if (node == 0 || node->content.data == 0)
        return "";
    return (const char *)node->content.data;
}

unsigned long xml_node_line(const struct xml_node *node)
{
    return node ? node->line : 0;
}

size_t xml_node_attributes(const struct xml_node *node)
{
    return node ? node->attribute_count : 0;
}

const char *xml_node_attribute_name(const struct xml_node *node, size_t index)
{
    if (node == 0 || index >= node->attribute_count)
        return 0;
    return (const char *)node->attributes[index].name.data;
}

const char *xml_node_attribute_value(const struct xml_node *node,
                                     size_t index)
{
    if (node == 0 || index >= node->attribute_count)
        return 0;
    if (node->attributes[index].value.data == 0)
        return "";
    return (const char *)node->attributes[index].value.data;
}

const char *xml_node_attribute(const struct xml_node *node, const char *name)
{
    size_t i;

    if (node == 0 || name == 0)
        return 0;
    for (i = 0; i < node->attribute_count; i++)
    {
        if (strcmp((const char *)node->attributes[i].name.data, name) == 0)
            return xml_node_attribute_value(node, i);
    }
    return 0;
}

struct xml_node *xml_node_find_child(const struct xml_node *node,
                                     const char *tag)
{
    size_t i;

    if (node == 0 || tag == 0)
        return 0;
    for (i = 0; i < node->child_count; i++)
    {
        if (strcmp(xml_node_tag(node->children[i]), tag) == 0)
            return node->children[i];
    }
    return 0;
}
