// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// Reads the simple values of an XMP packet that an XML parser refuses. Exiv2 drops every tag of
// such a packet, although one wrong character usually ruins one value only. The scan knows
// nothing of Exiv2 and registers no namespace: it reads text.
namespace metadatautil::xmp_recovery {

// A simple property: `prefix` and `name` as the packet spells them, `value` as UTF-8 text with
// the entities decoded
struct Field {
    std::string prefix;
    std::string name;
    std::string value;
};

// The properties of the packet that can be trusted, in the order of the packet, at most
// `maxFields`. A property is read from an attribute of a top-level rdf:Description, or from an
// element that is a direct child of it and holds only text. Lists and nested resources are not
// read, and neither is a value whose limits are unclear (a quote or an end tag is missing and
// the next one could belong to another property). A property that occurs more than once gives
// its first readable value. Entities the packet declares are not expanded. Reads nothing outside
// `packet`, takes time proportional to its size and keeps no recursion.
std::vector<Field> recoverFields(std::string_view packet, size_t maxFields);

}  // namespace metadatautil::xmp_recovery
