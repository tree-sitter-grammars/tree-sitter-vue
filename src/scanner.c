#include "tag.h"
#include "tree_sitter/array.h"
#include "tree_sitter/parser.h"

#include <wctype.h>

enum TokenType {
    START_TAG_NAME,
    SCRIPT_START_TAG_NAME,
    STYLE_START_TAG_NAME,
    END_TAG_NAME,
    ERRONEOUS_END_TAG_NAME,
    SELF_CLOSING_TAG_DELIMITER,
    IMPLICIT_END_TAG,
    RAW_TEXT,
    COMMENT,
    TEMPLATE_START_TAG_NAME,
    TEXT_FRAGMENT,
    INTERPOLATION_TEXT,
};

typedef struct {
    Array(Tag) tags;
} Scanner;

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

// Tags that do not fit in the buffer are only counted.
static unsigned serialize(Scanner *scanner, char *buffer) {
    uint16_t tag_count = scanner->tags.size > UINT16_MAX ? UINT16_MAX : scanner->tags.size;
    uint16_t serialized_tag_count = 0;
    unsigned size = 2 * sizeof(uint16_t);

    for (; serialized_tag_count < tag_count; serialized_tag_count++) {
        Tag tag = scanner->tags.contents[serialized_tag_count];
        unsigned tag_size = tag.type == CUSTOM ? 1 + sizeof(tag.name_hash) : 1;
        if (size + tag_size > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
            break;
        }
        buffer[size] = (char)tag.type;
        memcpy(&buffer[size + 1], &tag.name_hash, tag_size - 1);
        size += tag_size;
    }

    memcpy(&buffer[0], &serialized_tag_count, sizeof(uint16_t));
    memcpy(&buffer[sizeof(uint16_t)], &tag_count, sizeof(uint16_t));
    return size;
}

static void deserialize(Scanner *scanner, const char *buffer, unsigned length) {
    array_clear(&scanner->tags);
    if (length == 0) {
        return;
    }

    uint16_t serialized_tag_count, tag_count;
    memcpy(&serialized_tag_count, &buffer[0], sizeof(uint16_t));
    memcpy(&tag_count, &buffer[sizeof(uint16_t)], sizeof(uint16_t));
    unsigned size = 2 * sizeof(uint16_t);

    array_reserve(&scanner->tags, tag_count);
    for (unsigned i = 0; i < tag_count; i++) {
        Tag tag = {END_, 0};
        if (i < serialized_tag_count) {
            tag.type = (TagType)(uint8_t)buffer[size++];
            if (tag.type == CUSTOM) {
                memcpy(&tag.name_hash, &buffer[size], sizeof(tag.name_hash));
                size += sizeof(tag.name_hash);
            }
        }
        array_push(&scanner->tags, tag);
    }
}

static inline bool is_letter(int32_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

static inline bool is_tag_name_char(int32_t c) {
    return is_letter(c) || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':' || c >= 0x80;
}

// Returns a tag of type END_ if there is no tag name. Unlike in HTML, case
// matters: `<link>` is an HTML element, but `<Link>` is a component.
static Tag scan_tag_name(TSLexer *lexer) {
    Tag tag = {END_, 0};
    if (!is_letter(lexer->lookahead)) {
        return tag;
    }

    char name[sizeof(TAG_TYPES_BY_TAG_NAME[0].tag_name)] = {0};
    uint32_t hash = 2166136261u; // FNV-1a
    unsigned length = 0;
    for (; is_tag_name_char(lexer->lookahead); length++) {
        int32_t c = lexer->lookahead;
        if (length < sizeof(name)) {
            name[length] = c < 0x80 ? (char)c : '?';
        }
        hash = (hash ^ (uint32_t)c) * 16777619u;
        advance(lexer);
    }

    tag.type = length < sizeof(name) ? tag_type_for_name(name) : CUSTOM;
    if (tag.type == CUSTOM) {
        tag.name_hash = hash;
    }
    return tag;
}

static bool scan_comment(TSLexer *lexer) {
    for (int i = 0; i < 2; i++) {
        if (lexer->lookahead != '-') {
            return false;
        }
        advance(lexer);
    }

    // The opening dashes count: `<!-->` is a complete comment.
    unsigned dashes = 2;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (c == '>' && dashes >= 2) {
            lexer->result_symbol = COMMENT;
            lexer->mark_end(lexer);
            return true;
        }
        dashes = c == '-' ? dashes + 1 : 0;
    }
    return false;
}

static bool scan_raw_text(Scanner *scanner, TSLexer *lexer) {
    if (scanner->tags.size == 0) {
        return false;
    }

    bool has_text = false;
    lexer->result_symbol = RAW_TEXT;
    while (!lexer->eof(lexer)) {
        if (lexer->lookahead != '<') {
            advance(lexer);
        } else {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead == '/') {
                advance(lexer);
                Tag tag = scan_tag_name(lexer);
                if (tag_eq(array_back(&scanner->tags), &tag) &&
                    (iswspace(lexer->lookahead) || lexer->lookahead == '/' || lexer->lookahead == '>')) {
                    return has_text;
                }
            }
        }
        has_text = true;
    }
    lexer->mark_end(lexer);
    return has_text;
}

static bool close_implicitly(Scanner *scanner, TSLexer *lexer) {
    (void)array_pop(&scanner->tags);
    lexer->result_symbol = IMPLICIT_END_TAG;
    return true;
}

// Leaves the end of the token where the caller marked it.
static bool scan_implicit_end_tag(Scanner *scanner, TSLexer *lexer) {
    if (scanner->tags.size == 0) {
        return false;
    }
    if (lexer->eof(lexer)) {
        return close_implicitly(scanner, lexer);
    }

    const Tag *parent = array_back(&scanner->tags);
    if (lexer->lookahead != '/') {
        Tag tag = scan_tag_name(lexer);
        return tag.type != END_ && !tag_can_contain(parent, &tag) && close_implicitly(scanner, lexer);
    }

    // An end tag also closes all elements inside the one it belongs to.
    advance(lexer);
    Tag tag = scan_tag_name(lexer);
    if (tag.type == END_ || tag_eq(parent, &tag)) {
        return false;
    }
    for (unsigned i = scanner->tags.size - 1; i > 0; i--) {
        if (tag_eq(&scanner->tags.contents[i - 1], &tag)) {
            return close_implicitly(scanner, lexer);
        }
    }
    return false;
}

static bool scan_start_tag_name(Scanner *scanner, TSLexer *lexer) {
    Tag tag = scan_tag_name(lexer);
    if (tag.type == END_) {
        return false;
    }
    array_push(&scanner->tags, tag);
    switch (tag.type) {
        case TEMPLATE:
            lexer->result_symbol = TEMPLATE_START_TAG_NAME;
            break;
        case SCRIPT:
            lexer->result_symbol = SCRIPT_START_TAG_NAME;
            break;
        case STYLE:
            lexer->result_symbol = STYLE_START_TAG_NAME;
            break;
        default:
            lexer->result_symbol = START_TAG_NAME;
            break;
    }
    lexer->mark_end(lexer);
    return true;
}

static bool scan_end_tag_name(Scanner *scanner, TSLexer *lexer) {
    Tag tag = scan_tag_name(lexer);
    if (tag.type == END_) {
        return false;
    }
    if (scanner->tags.size > 0 && tag_eq(array_back(&scanner->tags), &tag)) {
        (void)array_pop(&scanner->tags);
        lexer->result_symbol = END_TAG_NAME;
    } else {
        lexer->result_symbol = ERRONEOUS_END_TAG_NAME;
    }
    lexer->mark_end(lexer);
    return true;
}

static bool scan_self_closing_tag_delimiter(Scanner *scanner, TSLexer *lexer) {
    advance(lexer);
    if (lexer->lookahead != '>' || scanner->tags.size == 0) {
        return false;
    }
    advance(lexer);
    (void)array_pop(&scanner->tags);
    lexer->result_symbol = SELF_CLOSING_TAG_DELIMITER;
    lexer->mark_end(lexer);
    return true;
}

// Only `}}` ends an interpolation, but `{{` means that it was not closed.
static bool scan_interpolation_text(TSLexer *lexer) {
    bool has_text = false;
    lexer->result_symbol = INTERPOLATION_TEXT;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        lexer->mark_end(lexer);
        advance(lexer);
        if ((c == '{' || c == '}') && lexer->lookahead == c) {
            return c == '}' && has_text;
        }
        has_text = true;
    }
    return false;
}

static inline bool is_markup(int32_t c, int32_t next) {
    return c == '<' ? is_letter(next) || next == '/' || next == '!' || next == '?' : c == '{' && next == '{';
}

// Scans text up to the next tag, comment, or interpolation, without the
// whitespace at the end.
static bool scan_text_fragment(TSLexer *lexer, bool has_text) {
    lexer->result_symbol = TEXT_FRAGMENT;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (is_markup(c, lexer->lookahead)) {
            break;
        }
        if (!iswspace(c)) {
            lexer->mark_end(lexer);
            has_text = true;
        }
    }
    return has_text;
}

static bool scan(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    // All symbols are valid during error recovery.
    bool recovering = valid_symbols[RAW_TEXT] && valid_symbols[START_TAG_NAME];

    if (valid_symbols[RAW_TEXT] && !recovering) {
        return scan_raw_text(scanner, lexer);
    }
    if (valid_symbols[INTERPOLATION_TEXT] && !recovering) {
        return scan_interpolation_text(lexer);
    }

    // Implicit end tags go before the whitespace.
    lexer->mark_end(lexer);

    if (valid_symbols[IMPLICIT_END_TAG] && !recovering && scanner->tags.size > 0 &&
        tag_is_void(array_back(&scanner->tags))) {
        return close_implicitly(scanner, lexer);
    }

    while (iswspace(lexer->lookahead)) {
        skip(lexer);
    }

    if (lexer->eof(lexer)) {
        return valid_symbols[IMPLICIT_END_TAG] && scan_implicit_end_tag(scanner, lexer);
    }

    if (lexer->lookahead == '<') {
        advance(lexer);
        if (lexer->lookahead == '!') {
            advance(lexer);
            return valid_symbols[COMMENT] && scan_comment(lexer);
        }
        if (valid_symbols[TEXT_FRAGMENT] && !recovering && !is_markup('<', lexer->lookahead)) {
            lexer->mark_end(lexer);
            return scan_text_fragment(lexer, true);
        }
        return valid_symbols[IMPLICIT_END_TAG] && scan_implicit_end_tag(scanner, lexer);
    }

    if (valid_symbols[TEXT_FRAGMENT] && !recovering) {
        return scan_text_fragment(lexer, false);
    }

    if (lexer->lookahead == '/') {
        return valid_symbols[SELF_CLOSING_TAG_DELIMITER] && scan_self_closing_tag_delimiter(scanner, lexer);
    }

    if (recovering) {
        return false;
    }
    if (valid_symbols[START_TAG_NAME]) {
        return scan_start_tag_name(scanner, lexer);
    }
    return (valid_symbols[END_TAG_NAME] || valid_symbols[ERRONEOUS_END_TAG_NAME]) &&
           scan_end_tag_name(scanner, lexer);
}

void *tree_sitter_vue_external_scanner_create() {
    Scanner *scanner = (Scanner *)ts_calloc(1, sizeof(Scanner));
    return scanner;
}

bool tree_sitter_vue_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    Scanner *scanner = (Scanner *)payload;
    return scan(scanner, lexer, valid_symbols);
}

unsigned tree_sitter_vue_external_scanner_serialize(void *payload, char *buffer) {
    Scanner *scanner = (Scanner *)payload;
    return serialize(scanner, buffer);
}

void tree_sitter_vue_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    Scanner *scanner = (Scanner *)payload;
    deserialize(scanner, buffer, length);
}

void tree_sitter_vue_external_scanner_destroy(void *payload) {
    Scanner *scanner = (Scanner *)payload;
    array_delete(&scanner->tags);
    ts_free(scanner);
}
