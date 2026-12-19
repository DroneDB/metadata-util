// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <exiv2/exiv2.hpp>

#include <vector>

#include "json_writer.h"
#include "xmp_recovery.h"

// Turns Exiv2 metadata into the tag objects of PROTOCOL.md.
namespace metadatautil {

enum class TagDetail {
    // k, t, n, s and the component values v
    Full,
    // k, t, n, s
    Summary,
};

void writeTag(JsonWriter& writer, const Exiv2::Exifdatum& datum, TagDetail detail);
void writeTag(JsonWriter& writer, const Exiv2::Xmpdatum& datum, TagDetail detail);

// The fields read from a damaged XMP packet, as the tags Exiv2 would give for the same simple
// values (`Xmp.<prefix>.<name>`, type XmpText). Stops adding when the response is large enough.
void writeRecoveredTags(JsonWriter& writer, const std::vector<xmp_recovery::Field>& fields);

}  // namespace metadatautil
