// SPDX-License-Identifier: GPL-2.0-or-later
#include "xmp_packet.h"

#include <array>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace metadatautil {

namespace {

// Whether `kept` is `full` from its first '<' on, with something before it that `kept` lost
bool isPacketWithoutPrefix(std::string_view full, std::string_view kept) {
    const size_t start = full.find('<');
    return start != std::string_view::npos && start > 0 && full.substr(start) == kept;
}

// The bytes of the Exif tag that holds the packet of a TIFF
std::optional<std::string> readTiffPacket(Exiv2::Image& image) {
    const auto datum = image.exifData().findKey(Exiv2::ExifKey("Exif.Image.XMLPacket"));
    if (datum == image.exifData().end())
        return std::nullopt;
    std::string bytes(datum->size(), '\0');
    datum->copy(reinterpret_cast<Exiv2::byte*>(bytes.data()), Exiv2::invalidByteOrder);
    return bytes;
}

constexpr std::string_view PngXmpKeyword = "XML:com.adobe.xmp";
constexpr size_t PngSignatureBytes = 8;
// Length and type that start a chunk, and the checksum that ends it
constexpr size_t PngChunkHeaderBytes = 8;
constexpr size_t PngChunkCrcBytes = 4;
// Keyword, its NUL, the compression flag and the compression method of an iTXt chunk
constexpr size_t PngTextPrefixBytes = PngXmpKeyword.size() + 3;

// The text of the iTXt chunk after its language tag and its translated keyword, each ended by a NUL
std::optional<std::string> pngTextOf(std::string_view data) {
    const size_t languageEnd = data.find('\0', PngTextPrefixBytes);
    if (languageEnd == std::string_view::npos)
        return std::nullopt;
    const size_t keywordEnd = data.find('\0', languageEnd + 1);
    if (keywordEnd == std::string_view::npos)
        return std::nullopt;
    return std::string(data.substr(keywordEnd + 1));
}

// The text of the first uncompressed iTXt chunk of the XMP packet in a PNG. The walk follows the
// lengths of the chunks and never goes beyond the end of the file; every chunk is at least 12
// bytes, which bounds its number. Exiv2 reads the same chunk, but gives the text from its first '<'.
std::optional<std::string> readPngPacket(Exiv2::BasicIo& io) {
    if (io.open() != 0)
        return std::nullopt;
    Exiv2::IoCloser closer(io);

    const size_t fileSize = io.size();
    size_t offset = PngSignatureBytes;
    while (offset + PngChunkHeaderBytes + PngChunkCrcBytes <= fileSize) {
        std::array<Exiv2::byte, PngChunkHeaderBytes> header{};
        if (io.seek(static_cast<int64_t>(offset), Exiv2::BasicIo::beg) != 0 ||
            io.read(header.data(), header.size()) != header.size())
            return std::nullopt;
        const size_t length = (static_cast<size_t>(header[0]) << 24) | (static_cast<size_t>(header[1]) << 16) |
                              (static_cast<size_t>(header[2]) << 8) | header[3];
        const size_t dataBegin = offset + PngChunkHeaderBytes;
        if (length > fileSize - dataBegin - PngChunkCrcBytes)
            return std::nullopt;

        if (std::memcmp(header.data() + 4, "iTXt", 4) == 0 && length >= PngTextPrefixBytes) {
            std::string data(length, '\0');
            if (io.read(reinterpret_cast<Exiv2::byte*>(data.data()), length) != length)
                return std::nullopt;
            const bool isXmp = std::string_view(data).substr(0, PngXmpKeyword.size()) == PngXmpKeyword &&
                               data[PngXmpKeyword.size()] == '\0';
            // A flag of 1 says the text is compressed: it is not read here
            if (isXmp && data[PngXmpKeyword.size() + 1] == '\0')
                return pngTextOf(data);
        }
        offset = dataBegin + length + PngChunkCrcBytes;
    }
    return std::nullopt;
}

// The packet as the file holds it, for the formats that give Exiv2's decoder less than that
std::optional<std::string> readFullPacket(Exiv2::Image& image) {
    if (image.mimeType() == "image/png")
        return readPngPacket(image.io());
    return readTiffPacket(image);
}

}  // namespace

bool hasDamagedXmp(const Exiv2::Image& image) {
    const Exiv2::XmpData& xmpData = image.xmpData();
    if (!xmpData.empty() || xmpData.xmpPacket().empty())
        return false;
    Exiv2::XmpData scratch;
    return Exiv2::XmpParser::decode(scratch, xmpData.xmpPacket()) != 0;
}

void keepXmpPacket(Exiv2::Image& image) {
    image.writeXmpFromPacket(true);

    // The formats whose reader drops the bytes before the first '<' write what it kept. The file
    // itself still has the bytes; the packet counts only when it is the one Exiv2 read.
    const std::optional<std::string> full = readFullPacket(image);
    if (full && isPacketWithoutPrefix(*full, image.xmpData().xmpPacket())) {
        image.xmpData().setPacket(*full);
        image.xmpPacket() = *full;
    }

    // The JPEG and TIFF writers set this from writeXmpFromPacket(), the CR2 and ORF writers do not and
    // would write the tags. Last, because setPacket() resets it.
    image.xmpData().usePacket(true);
}

}  // namespace metadatautil
