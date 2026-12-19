// SPDX-License-Identifier: GPL-2.0-or-later
#include "xmp_recovery.h"

#include <algorithm>
#include <cstdint>
#include <unordered_set>
#include <utility>

#include "utf8.h"

namespace metadatautil::xmp_recovery {

namespace {

using std::string_view;

constexpr size_t npos = string_view::npos;

// Elements open at once at most. A packet nested deeper is not metadata, and the limit keeps the
// bookkeeping of the scan small.
constexpr size_t MaxDepth = 64;

// ---------------------------------------------------------------------------------------------
// Characters and names

bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool isControl(char c) {
    const auto byte = static_cast<unsigned char>(c);
    return byte < 0x20 || byte == 0x7F;
}

// Between the attributes of a tag, white space and control bytes (a NUL, say) are alike: junk
bool isJunkSpace(char c) {
    return isSpace(c) || isControl(c);
}

bool isNameStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}

bool isNameChar(char c) {
    return isNameStart(c) || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == ':';
}

size_t skipSpaces(string_view text, size_t pos) {
    while (pos < text.size() && isSpace(text[pos]))
        ++pos;
    return pos;
}

bool isBlank(string_view text) {
    return skipSpaces(text, 0) == text.size();
}

// Length of the name that starts at `pos`; 0 when there is none
size_t nameLength(string_view text, size_t pos) {
    if (pos >= text.size() || !isNameStart(text[pos]))
        return 0;
    size_t end = pos + 1;
    while (end < text.size() && isNameChar(text[end]))
        ++end;
    return end - pos;
}

// The end of the token that starts at `pos`: where white space, a tag end or the next tag begins
size_t endOfToken(string_view text, size_t pos) {
    while (pos < text.size()) {
        const char c = text[pos];
        if (isJunkSpace(c) || c == '>' || c == '<' || (c == '/' && pos + 1 < text.size() && text[pos + 1] == '>'))
            break;
        ++pos;
    }
    return pos;
}

// `prefix:name`, or a name that has no prefix (then `prefixed` is false)
struct Name {
    string_view full;
    string_view prefix;
    string_view local;
    bool prefixed = false;
};

Name splitName(string_view full) {
    Name name;
    name.full = full;
    const size_t colon = full.find(':');
    if (colon != npos && colon > 0 && colon + 1 < full.size() && full.find(':', colon + 1) == npos) {
        name.prefix = full.substr(0, colon);
        name.local = full.substr(colon + 1);
        name.prefixed = true;
    }
    return name;
}

// The names of the XML syntax, which hold no photo data
bool isSyntaxName(const Name& name) {
    return name.prefixed ? (name.prefix == "xmlns" || name.prefix == "xml") : name.full == "xmlns";
}

// A name that can be a property: prefixed, and not one of the prefixes that structure the packet
bool isDataName(const Name& name) {
    return name.prefixed && !isSyntaxName(name) && name.prefix != "rdf" && name.prefix != "x";
}

bool isDescription(const Name& name) {
    return name.full == "rdf:Description";
}

// The elements around the descriptions. xapmeta is the old name of xmpmeta, which the XMP toolkit
// accepts too.
bool isWrapper(const Name& name) {
    return name.full == "rdf:RDF" || (name.prefixed && (name.local == "xmpmeta" || name.local == "xapmeta"));
}

// ---------------------------------------------------------------------------------------------
// Markup

enum class Markup { Literal, Comment, Instruction, CData, Declaration, EndTag, StartTag };

// What the '<' at `pos` begins. A '<' that begins none of these is a character of the text.
Markup classifyMarkup(string_view text, size_t pos) {
    if (pos + 1 >= text.size())
        return Markup::Literal;
    switch (text[pos + 1]) {
        case '/':
            return Markup::EndTag;
        case '?':
            return Markup::Instruction;
        case '!':
            if (text.compare(pos, 4, "<!--") == 0)
                return Markup::Comment;
            return text.compare(pos, 9, "<![CDATA[") == 0 ? Markup::CData : Markup::Declaration;
        default:
            break;
    }
    const size_t length = nameLength(text, pos + 1);
    return length > 0 && splitName(text.substr(pos + 1, length)).prefixed ? Markup::StartTag : Markup::Literal;
}

bool containsMarkup(string_view text) {
    for (size_t pos = text.find('<'); pos != npos; pos = text.find('<', pos + 1)) {
        if (classifyMarkup(text, pos) != Markup::Literal)
            return true;
    }
    return false;
}

// The position after `terminator`, looked for from `from`; npos when it never comes
size_t endAfter(string_view text, size_t from, string_view terminator) {
    const size_t pos = text.find(terminator, from);
    return pos == npos ? npos : pos + terminator.size();
}

// The position after the declaration that starts at `pos` (<!DOCTYPE ...>). Quoted text, comments
// and the internal subset in [] can hold a '>' that does not end it. What the subset declares is
// never used.
size_t endOfDeclaration(string_view text, size_t pos) {
    int depth = 0;
    for (size_t i = pos + 2; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '"' || c == '\'') {
            i = text.find(c, i + 1);
            if (i == npos)
                return npos;
        } else if (c == '<' && text.compare(i, 4, "<!--") == 0) {
            const size_t end = endAfter(text, i + 4, "-->");
            if (end == npos)
                return npos;
            i = end - 1;
        } else if (c == '[') {
            ++depth;
        } else if (c == ']') {
            --depth;
        } else if (c == '>' && depth <= 0) {
            return i + 1;
        }
    }
    return npos;
}

// ---------------------------------------------------------------------------------------------
// Values

enum class Context {
    // The value of an attribute: a tab is a space, and so is a line end (CR LF is one line end)
    Attribute,
    // The text of an element: line ends are one line feed
    Text,
};

// Characters that XML 1.0 permits
bool isXmlChar(uint32_t c) {
    return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) ||
           (c >= 0x10000 && c <= 0x10FFFF);
}

void appendUtf8(std::string& out, uint32_t c) {
    if (c < 0x80) {
        out.push_back(static_cast<char>(c));
    } else if (c < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (c >> 6)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (c >> 12)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (c >> 18)));
        out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
}

int digitValue(char c, bool hex) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (hex && c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (hex && c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// The reference that starts at `pos` ('&'): one of the five predefined entities or a numeric
// character reference. `length` is 0 for anything else (a bare '&', a name the packet declares
// or does not declare), which stays text. `permitted` is false for a reference to a character
// that XML does not permit.
struct Reference {
    size_t length = 0;
    bool permitted = true;
};

Reference appendReference(string_view raw, size_t pos, std::string& out) {
    struct Predefined {
        string_view text;
        char value;
    };
    static constexpr Predefined predefined[] = {
        {"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''}};
    for (const auto& entity : predefined) {
        if (raw.compare(pos, entity.text.size(), entity.text) == 0) {
            out.push_back(entity.value);
            return {entity.text.size(), true};
        }
    }
    if (raw.compare(pos, 2, "&#") != 0)
        return {};

    const bool hex = pos + 2 < raw.size() && raw[pos + 2] == 'x';
    size_t i = pos + (hex ? 3 : 2);
    uint32_t code = 0;
    size_t digits = 0;
    for (; i < raw.size(); ++i) {
        const int digit = digitValue(raw[i], hex);
        if (digit < 0)
            break;
        // Saturates above the last code point, so that a long run of digits cannot wrap around
        code = std::min<uint32_t>(code * (hex ? 16 : 10) + static_cast<uint32_t>(digit), 0x110000);
        ++digits;
    }
    if (digits == 0 || i >= raw.size() || raw[i] != ';')
        return {};
    if (!isXmlChar(code))
        return {i + 1 - pos, false};
    appendUtf8(out, code);
    return {i + 1 - pos, true};
}

// Whether `text` (valid UTF-8 already) holds only characters that XML 1.0 permits
bool hasOnlyXmlChars(string_view text) {
    for (size_t i = 0; i < text.size(); ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        if (byte < 0x20 && byte != 0x9 && byte != 0xA && byte != 0xD)
            return false;
        // U+FFFE and U+FFFF
        if (byte == 0xEF && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0xBF &&
            static_cast<unsigned char>(text[i + 2]) >= 0xBE)
            return false;
    }
    return true;
}

// The value of `raw` as an XML parser would read it. False when the value must be discarded: it
// is not valid UTF-8, or it holds a character that XML does not permit.
bool decodeValue(string_view raw, Context context, std::string& out) {
    out.clear();
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '&') {
            const Reference reference = appendReference(raw, i, out);
            if (!reference.permitted)
                return false;
            if (reference.length > 0) {
                i += reference.length - 1;
                continue;
            }
        }
        const bool lineEnd = c == '\r' || c == '\n';
        if (c == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n')
            ++i;
        if (context == Context::Attribute && (lineEnd || c == '\t'))
            out.push_back(' ');
        else
            out.push_back(lineEnd ? '\n' : c);
    }
    return utf8::isValid(out) && hasOnlyXmlChars(out);
}

// ---------------------------------------------------------------------------------------------
// Quoted attribute values
//
// A missing quote makes a value run on into the next attribute, or into the next tag. These
// functions tell such a value from one that can be trusted.

// The name before the '=' at `equals`, when it follows white space; empty otherwise. Looks back from
// the '=' only, and never beyond the '=' before it.
string_view nameBeforeEquals(string_view raw, size_t equals) {
    size_t begin = equals;
    while (begin > 0 && isSpace(raw[begin - 1]))
        --begin;
    const size_t nameEnd = begin;
    while (begin > 0 && isNameChar(raw[begin - 1]))
        --begin;
    if (begin == nameEnd || begin == 0 || !isSpace(raw[begin - 1]))
        return {};
    return raw.substr(begin, nameEnd - begin);
}

struct AttributeStarts {
    // `raw` holds white space, a name and '=', so a quote is missing before the name. A name with
    // no prefix can be a word of the value: it counts only with a quote or the end of the value
    // after the '='
    bool inside = false;
    // The last of them ends the value: the quote that ended it opens the value of the next attribute
    bool atEnd = false;
};

AttributeStarts findAttributeStarts(string_view raw) {
    AttributeStarts starts;
    for (size_t equals = raw.find('='); equals != npos; equals = raw.find('=', equals + 1)) {
        const string_view name = nameBeforeEquals(raw, equals);
        if (name.empty())
            continue;
        const size_t after = skipSpaces(raw, equals + 1);
        if (after == raw.size())
            starts.inside = starts.atEnd = true;
        else if (raw[after] == '"' || raw[after] == '\'' || (isNameStart(name.front()) && splitName(name).prefixed))
            starts.inside = true;
    }
    return starts;
}

// Whether the quote at `close` can end a value: what follows, after white space, is the end of the
// tag or of the packet, or another attribute. Anything else (a word, another quote) means that the
// quote can be a character of the value. Without white space only an attribute with a prefix counts.
//
// The look-ahead stops at the next quote at the latest, and the scan asks once for each value that
// it returns: no byte is looked at again for another value.
bool endsValue(string_view text, size_t close) {
    size_t next = close + 1;
    while (next < text.size() && isJunkSpace(text[next]))
        ++next;
    if (next >= text.size())
        return true;
    if (text[next] == '>' || text[next] == '<' || text.compare(next, 2, "/>") == 0)
        return true;

    const size_t length = nameLength(text, next);
    if (length == 0 || (next == close + 1 && !splitName(text.substr(next, length)).prefixed))
        return false;
    const size_t after = skipSpaces(text, next + length);
    // The packet can be cut in the name of the attribute
    return after >= text.size() || text[after] == '=';
}

enum class ValueOutcome { Accepted, Discarded, Stop };

struct QuotedValue {
    ValueOutcome outcome = ValueOutcome::Stop;
    string_view raw;
    // The position after the closing quote
    size_t next = 0;
};

// The value whose opening quote is at `open`
QuotedValue readQuotedValue(string_view text, size_t open) {
    const char quote = text[open];
    size_t begin = open + 1;
    bool discard = false;
    for (;;) {
        const size_t close = text.find(quote, begin);
        if (close == npos)
            return {};
        const string_view raw = text.substr(begin, close - begin);
        const AttributeStarts starts = findAttributeStarts(raw);
        const bool angle = raw.find_first_of("<>") != string_view::npos;

        // The value swallowed the markup that follows: where the tags are, is unclear from here
        if (angle && (starts.inside || containsMarkup(raw)))
            return {};
        if (starts.atEnd && !angle) {
            // The quote that ended this value opens the value of the next attribute: that one goes too
            discard = true;
            begin = close + 1;
            continue;
        }
        if (angle || starts.inside || !endsValue(text, close))
            discard = true;
        return {discard ? ValueOutcome::Discarded : ValueOutcome::Accepted, raw, close + 1};
    }
}

// ---------------------------------------------------------------------------------------------
// The scan

enum class Role {
    // x:xmpmeta and rdf:RDF around the packet
    Wrapper,
    // An rdf:Description whose ancestors are all wrappers
    Description,
    // A direct child of a top-level Description that can hold a simple value
    Property,
    Other,
};

struct Element {
    Name name;
    Role role = Role::Other;
    // The first byte after the start tag
    size_t contentStart = 0;
    // The value is not sure: markup (a comment, say) was skipped inside the element, its start tag
    // holds junk, or what closes it may be a part of the value
    bool tainted = false;
    bool hasChild = false;
    // Text that is not white space
    bool hasText = false;
};

struct StartTag {
    // Ended by '>' or '/>'
    bool terminated = false;
    bool selfClosing = false;
    // An attribute that is not xmlns or xml: the element is not a plain property
    bool otherAttributes = false;
    // Something that is no attribute, or an attribute whose value is not sure: the '>' that ended the
    // tag can be a damaged character of the value of the element
    bool junk = false;
};

class Recovery {
public:
    Recovery(string_view packet, size_t maxFields) : packet_(packet), maxFields_(maxFields) {
        stack_.reserve(MaxDepth);
    }

    std::vector<Field> run() {
        while (!stopped_ && pos_ < packet_.size()) {
            if (packet_[pos_] == '<')
                scanMarkup();
            else
                scanText();
        }
        stop();
        std::vector<Field> fields;
        fields.reserve(entries_.size());
        for (auto& entry : entries_)
            fields.push_back(std::move(entry.field));
        return fields;
    }

private:
    struct Entry {
        Field field;
        // Read from an element, not from an attribute
        bool fromElement = false;
        // The top-level Description it belongs to
        size_t description = 0;
    };

    // ----- tokens

    void scanMarkup() {
        switch (classifyMarkup(packet_, pos_)) {
            case Markup::Literal:
                scanText();
                break;
            case Markup::StartTag:
                scanStartTag();
                break;
            case Markup::EndTag:
                scanEndTag();
                break;
            case Markup::Comment:
                skipTo(endAfter(packet_, pos_ + 4, "-->"));
                break;
            case Markup::Instruction:
                skipTo(endAfter(packet_, pos_ + 2, "?>"));
                break;
            case Markup::CData:
                skipTo(endAfter(packet_, pos_ + 9, "]]>"));
                break;
            case Markup::Declaration:
                skipTo(endOfDeclaration(packet_, pos_));
                break;
        }
    }

    // Skips markup that holds no data. One that never ends cuts the packet. Inside an element it
    // makes the text of that element unusable.
    void skipTo(size_t end) {
        if (end == npos) {
            stop();
            return;
        }
        if (!stack_.empty())
            stack_.back().tainted = true;
        pos_ = end;
    }

    // Text up to the next markup. The first byte is text even when it is a '<'.
    void scanText() {
        size_t end = pos_ + 1;
        for (;;) {
            end = packet_.find('<', end);
            if (end == npos) {
                end = packet_.size();
                break;
            }
            if (classifyMarkup(packet_, end) != Markup::Literal)
                break;
            ++end;
        }
        if (!stack_.empty()) {
            Element& top = stack_.back();
            if (top.role == Role::Property && !top.hasChild && !isBlank(packet_.substr(pos_, end - pos_)))
                top.hasText = true;
        }
        pos_ = end;
    }

    void scanStartTag() {
        const size_t length = nameLength(packet_, pos_ + 1);
        const Name name = splitName(packet_.substr(pos_ + 1, length));
        pos_ += 1 + length;

        if (!stack_.empty() && stack_.back().role == Role::Property) {
            // A property with text and a child: it is not clear which one is the value
            if (stack_.back().hasText) {
                stop();
                return;
            }
            stack_.back().hasChild = true;
        }

        Role role = roleOfChild(name);
        if (role == Role::Description)
            ++description_;
        const StartTag tag = readStartTag(role == Role::Description);
        if (stopped_)
            return;
        // A tag that never ended may have had attributes that are lost
        if (role == Role::Property && (!tag.terminated || tag.otherAttributes))
            role = Role::Other;

        if (tag.selfClosing) {
            if (role == Role::Property && !tag.junk)
                emit(name, std::string(), true);
            return;
        }
        if (stack_.size() >= MaxDepth) {
            stop();
            return;
        }
        Element element;
        element.name = name;
        element.role = role;
        element.contentStart = pos_;
        element.tainted = tag.junk;
        stack_.push_back(element);
    }

    Role roleOfChild(const Name& name) const {
        const Role parent = stack_.empty() ? Role::Wrapper : stack_.back().role;
        if (parent == Role::Wrapper) {
            if (isDescription(name))
                return Role::Description;
            return isWrapper(name) ? Role::Wrapper : Role::Other;
        }
        return parent == Role::Description && isDataName(name) ? Role::Property : Role::Other;
    }

    // The attributes of a start tag, up to and including its '>'. The data attributes are
    // collected when `collect`. A tag that is not closed by the next '<' is left as it is.
    StartTag readStartTag(bool collect) {
        StartTag tag;
        while (!stopped_) {
            for (; pos_ < packet_.size() && isJunkSpace(packet_[pos_]); ++pos_)
                tag.junk = tag.junk || !isSpace(packet_[pos_]);
            if (pos_ >= packet_.size())
                break;
            const char c = packet_[pos_];
            if (c == '>') {
                ++pos_;
                tag.terminated = true;
                break;
            }
            if (c == '<')
                break;
            if (c == '/' && pos_ + 1 < packet_.size() && packet_[pos_ + 1] == '>') {
                pos_ += 2;
                tag.terminated = tag.selfClosing = true;
                break;
            }
            if (isNameStart(c)) {
                readAttribute(tag, collect);
            } else {
                const size_t start = pos_;
                skipJunk();
                if (packet_.substr(start, pos_ - start) != "/")
                    tag.junk = true;
            }
        }
        return tag;
    }

    // A quote with no attribute before it, or any other byte that belongs to nothing
    void skipJunk() {
        const char c = packet_[pos_++];
        if (c != '"' && c != '\'')
            pos_ = endOfToken(packet_, pos_);
    }

    void readAttribute(StartTag& tag, bool collect) {
        const size_t length = nameLength(packet_, pos_);
        const Name name = splitName(packet_.substr(pos_, length));
        const size_t afterName = pos_ + length;
        const size_t equals = skipSpaces(packet_, afterName);
        if (equals >= packet_.size() || packet_[equals] != '=') {
            // A word that is no attribute
            tag.junk = true;
            pos_ = afterName;
            return;
        }
        if (!isSyntaxName(name))
            tag.otherAttributes = true;

        const size_t valueAt = skipSpaces(packet_, equals + 1);
        if (valueAt >= packet_.size() || (packet_[valueAt] != '"' && packet_[valueAt] != '\'')) {
            // No opening quote: the value cannot be told from what follows
            tag.junk = true;
            pos_ = endOfToken(packet_, valueAt);
            return;
        }
        const QuotedValue value = readQuotedValue(packet_, valueAt);
        if (value.outcome == ValueOutcome::Stop) {
            stop();
            return;
        }
        pos_ = value.next;
        if (value.outcome == ValueOutcome::Discarded)
            tag.junk = true;

        std::string text;
        if (collect && value.outcome == ValueOutcome::Accepted && isDataName(name) &&
            decodeValue(value.raw, Context::Attribute, text))
            emit(name, std::move(text), false);
    }

    void scanEndTag() {
        const size_t tagStart = pos_;
        // "</1234" is no end tag: the '<' is probably a damaged character of a value that goes on
        const size_t nameStart = pos_ + 2;
        if (!stack_.empty() && nameStart < packet_.size() && !isNameStart(packet_[nameStart]) &&
            !isSpace(packet_[nameStart]) && packet_[nameStart] != '>')
            stack_.back().tainted = true;
        const size_t length = nameLength(packet_, pos_ + 2);
        const Name name = splitName(packet_.substr(pos_ + 2, length));
        // The tag ends at '>', or before the next tag when the '>' is lost
        size_t end = pos_ + 2 + length;
        while (end < packet_.size() && packet_[end] != '>' && packet_[end] != '<')
            ++end;
        pos_ = end < packet_.size() && packet_[end] == '>' ? end + 1 : end;
        closeElement(name, tagStart);
    }

    // ----- structure

    size_t indexOfOpen(string_view name) const {
        for (size_t i = stack_.size(); i-- > 0;) {
            if (stack_[i].name.full == name)
                return i;
        }
        return npos;
    }

    // A property that holds text and no child: any end tag that closes none of its ancestors
    // can be its end tag, because a misspelled name does not change what the value is
    static bool isTextLeaf(const Element& element) {
        return element.role == Role::Property && element.hasText && !element.hasChild;
    }

    void closeElement(const Name& name, size_t tagStart) {
        if (stack_.empty())
            return;
        if (stack_.back().name.full == name.full) {
            // An end tag that matches an element from before a mismatch shows the structure is sound again
            const bool confirms = unconfirmed_ && stack_.size() <= confirmDepth_;
            popElement(tagStart);
            if (confirms)
                confirm();
            return;
        }
        const size_t open = indexOfOpen(name.full);
        if (open == npos && isTextLeaf(stack_.back())) {
            popElement(tagStart);
            return;
        }
        mismatch(name, open);
    }

    void popElement(size_t endTagStart) {
        const Element element = stack_.back();
        stack_.pop_back();
        if (element.role != Role::Property || element.hasChild || element.tainted)
            return;
        const string_view raw = packet_.substr(element.contentStart, endTagStart - element.contentStart);
        std::string text;
        if (raw.find_first_of("<>") == string_view::npos && decodeValue(raw, Context::Text, text))
            emit(element.name, std::move(text), true);
    }

    // An end tag that is not the one of the open element. `open` is the index of the element it
    // names, if one is open. It closes that one and what is inside it, or only the innermost element.
    // What follows may belong to other elements than it seems, so it waits until an end tag
    // matches again; a second mismatch before that ends the scan.
    void mismatch(const Name& name, size_t open) {
        if (unconfirmed_) {
            stop();
            return;
        }
        const size_t first = open == npos ? stack_.size() - 1 : open;
        const bool closesDescription = std::any_of(stack_.begin() + static_cast<std::ptrdiff_t>(first), stack_.end(),
                                                   [](const Element& e) { return e.role == Role::Description; });
        if (closesDescription && name.prefix != "rdf") {
            // Either the name of the Description is damaged in its end tag, or the start tag of an
            // element is lost and the properties read as children of the Description may be the
            // children of that element. They wait too: in the second case the end tag of the
            // Description is still to come, and it is the second mismatch.
            const auto firstOfDescription = std::find_if(entries_.begin(), entries_.end(), [this](const Entry& e) {
                return e.fromElement && e.description == description_;
            });
            committed_ = static_cast<size_t>(firstOfDescription - entries_.begin());
        }
        stack_.erase(stack_.begin() + static_cast<std::ptrdiff_t>(first), stack_.end());
        unconfirmed_ = true;
        confirmDepth_ = stack_.size();
    }

    // ----- fields

    void emit(const Name& name, std::string value, bool fromElement) {
        if (!isDataName(name) || !utf8::isValid(name.full))
            return;
        // The first value of a property wins
        if (!seen_.emplace(name.full).second)
            return;
        Entry entry;
        entry.field = Field{std::string(name.prefix), std::string(name.local), std::move(value)};
        entry.fromElement = fromElement;
        entry.description = description_;
        entries_.push_back(std::move(entry));
        if (!unconfirmed_)
            committed_ = entries_.size();
        if (entries_.size() >= maxFields_)
            stop();
    }

    void confirm() {
        unconfirmed_ = false;
        committed_ = entries_.size();
    }

    // Ends the scan. Fields read after a mismatch, which no end tag has confirmed, are dropped.
    void stop() {
        stopped_ = true;
        entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(committed_), entries_.end());
    }

    string_view packet_;
    size_t maxFields_;
    size_t pos_ = 0;
    bool stopped_ = false;

    std::vector<Element> stack_;
    // Number of the top-level Description that was opened last
    size_t description_ = 0;

    std::vector<Entry> entries_;
    std::unordered_set<std::string> seen_;
    // entries_ before this index are sure; the others wait for an end tag that confirms them
    size_t committed_ = 0;
    bool unconfirmed_ = false;
    // Open elements right after the mismatch: an end tag that closes one of them confirms
    size_t confirmDepth_ = 0;
};

}  // namespace

std::vector<Field> recoverFields(string_view packet, size_t maxFields) {
    if (maxFields == 0)
        return {};
    return Recovery(packet, maxFields).run();
}

}  // namespace metadatautil::xmp_recovery
