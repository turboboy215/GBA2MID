/*
 * Minimal read-only XML DOM parser.
 *
 * This replaces the third-party XML-C library used by the original GB2MID
 * source.  It implements the small part of the XML-C API that GB2MID calls:
 *
 *   xml_open_document()   parse a FILE*
 *   xml_document_root()   root element
 *   xml_node_children()   number of element children
 *   xml_node_child()      element child by index
 *   xml_node_name()       tag name
 *   xml_node_content()    concatenated character data
 *   xml_string_length()   byte length
 *   xml_string_copy()     copy bytes
 *
 * GBA2MID additions (all strings returned are NUL-terminated and owned by
 * the document; they stay valid until xml_free_document()):
 *
 *   xml_last_error()           why xml_open_document() returned NULL
 *   xml_node_tag()             tag name as a C string
 *   xml_node_text()            character data as a C string
 *   xml_node_line()            line number of the start tag
 *   xml_node_attribute()       attribute value by name, NULL if absent
 *   xml_node_attributes()      number of attributes
 *   xml_node_attribute_name()  attribute name by index
 *   xml_node_attribute_value() attribute value by index
 *   xml_node_find_child()      first element child with a given tag
 *
 * The parser is strict: mismatched or missing closing tags, a second root
 * element, malformed attributes and text outside the root are errors.
 *
 * Text is stored as UTF-8.  Standard entities (&amp; &lt; &gt; &quot; &apos;)
 * and numeric character references are decoded.  Comments, processing
 * instructions, DOCTYPE declarations and CDATA sections are handled.  Only
 * element children are counted/indexed, so indentation whitespace does not
 * shift the indexes used by GB2MID.
 */
#ifndef XML_H
#define XML_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xml_string;
struct xml_node;
struct xml_document;

struct xml_document *xml_open_document(FILE *file);
void xml_free_document(struct xml_document *document);

struct xml_node *xml_document_root(struct xml_document *document);

size_t xml_node_children(const struct xml_node *node);
struct xml_node *xml_node_child(const struct xml_node *node, size_t index);

struct xml_string *xml_node_name(const struct xml_node *node);
struct xml_string *xml_node_content(const struct xml_node *node);

size_t xml_string_length(const struct xml_string *string);
void xml_string_copy(const struct xml_string *string, uint8_t *buffer,
                     size_t count);

const char *xml_last_error(void);

const char *xml_node_tag(const struct xml_node *node);
const char *xml_node_text(const struct xml_node *node);
unsigned long xml_node_line(const struct xml_node *node);

size_t xml_node_attributes(const struct xml_node *node);
const char *xml_node_attribute_name(const struct xml_node *node, size_t index);
const char *xml_node_attribute_value(const struct xml_node *node,
                                     size_t index);
const char *xml_node_attribute(const struct xml_node *node, const char *name);

struct xml_node *xml_node_find_child(const struct xml_node *node,
                                     const char *tag);

#ifdef __cplusplus
}
#endif

#endif /* XML_H */
