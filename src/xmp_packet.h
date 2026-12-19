// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <exiv2/exiv2.hpp>

// The XMP packet of an image that Exiv2 refused to decode.
namespace metadatautil {

// Whether `image` (after readMetadata) holds an XMP packet that Exiv2 could not decode. A decode
// that fails leaves no tag, but keeps the packet: an image with a packet and no tag is damaged
// when the packet does not decode, and sound when it holds no property. Only an image in that
// state decodes the packet again.
bool hasDamagedXmp(const Exiv2::Image& image);

// Makes writeMetadata() write back the packet as the file holds it. Exiv2 would write the tags of
// the packet instead, and there are none: the packet would be lost.
//
// A TIFF, a PNG or a JPEG 2000 file gives the packet without the bytes before its first '<'. From
// the Exif tag XMLPacket of a TIFF and from an uncompressed text chunk of a PNG the packet is
// completed; the others lose these bytes.
void keepXmpPacket(Exiv2::Image& image);

}  // namespace metadatautil
