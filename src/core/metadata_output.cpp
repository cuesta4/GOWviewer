#include "core/metadata_output.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <sstream>
#include <vector>

namespace gowtex {
namespace {

std::string path_utf8(const std::filesystem::path &path) {
  const auto value = path.generic_u8string();
  return {reinterpret_cast<const char *>(value.data()), value.size()};
}

std::string json_string(const std::string &value) {
  std::string output;
  output.reserve(value.size() + 2);
  output.push_back('"');
  static constexpr char hex[] = "0123456789ABCDEF";
  for (const unsigned char character : value) {
    switch (character) {
    case '"':
      output += "\\\"";
      break;
    case '\\':
      output += "\\\\";
      break;
    case '\b':
      output += "\\b";
      break;
    case '\f':
      output += "\\f";
      break;
    case '\n':
      output += "\\n";
      break;
    case '\r':
      output += "\\r";
      break;
    case '\t':
      output += "\\t";
      break;
    default:
      if (character < 0x20) {
        output += "\\u00";
        output.push_back(hex[character >> 4u]);
        output.push_back(hex[character & 0x0fu]);
      } else {
        output.push_back(static_cast<char>(character));
      }
    }
  }
  output.push_back('"');
  return output;
}

std::string csv_field(const std::string &value) {
  if (value.find_first_of(",\"\r\n") == std::string::npos) {
    return value;
  }
  std::string output = "\"";
  for (const char character : value) {
    if (character == '"') {
      output += "\"\"";
    } else {
      output.push_back(character);
    }
  }
  output.push_back('"');
  return output;
}

std::string tsv_field(std::string value) {
  for (char &character : value) {
    if (character == '\t' || character == '\r' || character == '\n') {
      character = ' ';
    }
  }
  return value;
}

template <typename T>
std::string hex_value(T value, std::size_t width = sizeof(T) * 2) {
  std::ostringstream output;
  output << "0x" << std::uppercase << std::hex
         << std::setw(static_cast<int>(width)) << std::setfill('0') << value;
  return output.str();
}

template <std::size_t N>
std::string dword_array_json(const std::array<std::uint32_t, N> &values) {
  std::ostringstream output;
  output << '[';
  for (std::size_t index = 0; index < values.size(); ++index) {
    if (index) {
      output << ',';
    }
    output << values[index];
  }
  output << ']';
  return output.str();
}

} // namespace

std::string texture_to_json(const TextureOccurrence &texture,
                            bool include_schema) {
  std::ostringstream out;
  out << '{';
  if (include_schema) {
    out << "\"schema\":\"gowtex.texture-metadata.v1\",";
  }
  out << "\"id\":" << json_string(texture.id)
      << ",\"name\":" << json_string(texture.name) << ",\"source\":{";
  out << "\"wad\":" << json_string(path_utf8(texture.wad_relative_path))
      << ",\"absolutePath\":"
      << json_string(path_utf8(texture.wad_absolute_path))
      << ",\"origin\":" << json_string(texture.origin)
      << ",\"fileSize\":" << texture.wad_file_size
      << ",\"modifiedUtc\":" << json_string(texture.wad_modified_utc) << '}';
  out << ",\"chunk\":{";
  out << "\"index\":" << texture.chunk_index
      << ",\"offset\":" << texture.chunk_offset
      << ",\"payloadOffset\":" << texture.payload_offset
      << ",\"ddsOffset\":" << texture.dds_offset
      << ",\"alignedEndOffset\":" << texture.aligned_end_offset
      << ",\"type\":" << texture.chunk_type
      << ",\"subtype\":" << texture.chunk_subtype
      << ",\"declaredSize\":" << texture.declared_size
      << ",\"ddsSize\":" << texture.dds_size << '}';
  out << ",\"wrapper\":{";
  out << "\"kind\":" << texture.wrapper.kind
      << ",\"flags\":" << texture.wrapper.flags
      << ",\"name\":" << json_string(texture.wrapper.name)
      << ",\"unknown1\":" << json_string(hex_value(texture.wrapper.unknown1))
      << ",\"unknown2\":" << json_string(hex_value(texture.wrapper.unknown2))
      << ",\"rawHex\":" << json_string(bytes_to_hex(texture.wrapper.raw))
      << '}';
  out << ",\"dds\":{";
  out << "\"headerSize\":" << texture.dds.header_size
      << ",\"flags\":" << json_string(hex_value(texture.dds.flags))
      << ",\"width\":" << texture.dds.width
      << ",\"height\":" << texture.dds.height
      << ",\"pitchOrLinearSize\":" << texture.dds.pitch_or_linear_size
      << ",\"depth\":" << texture.dds.depth
      << ",\"mipmapCount\":" << texture.dds.mipmap_count
      << ",\"effectiveMipmapCount\":" << texture.effective_mip_count
      << ",\"reserved1\":" << dword_array_json(texture.dds.reserved1)
      << ",\"pixelFormat\":{";
  out << "\"size\":" << texture.dds.pixel_format_size
      << ",\"flags\":" << json_string(hex_value(texture.dds.pixel_format_flags))
      << ",\"fourCC\":" << json_string(hex_value(texture.dds.fourcc))
      << ",\"format\":" << json_string(texture.format_name)
      << ",\"rgbBitCount\":" << texture.dds.rgb_bit_count
      << ",\"rMask\":" << json_string(hex_value(texture.dds.r_mask))
      << ",\"gMask\":" << json_string(hex_value(texture.dds.g_mask))
      << ",\"bMask\":" << json_string(hex_value(texture.dds.b_mask))
      << ",\"aMask\":" << json_string(hex_value(texture.dds.a_mask)) << '}';
  out << ",\"caps\":" << json_string(hex_value(texture.dds.caps))
      << ",\"caps2\":" << json_string(hex_value(texture.dds.caps2))
      << ",\"caps3\":" << json_string(hex_value(texture.dds.caps3))
      << ",\"caps4\":" << json_string(hex_value(texture.dds.caps4))
      << ",\"reserved2\":" << texture.dds.reserved2
      << ",\"faceCount\":" << texture.face_count
      << ",\"expectedSize\":" << texture.expected_dds_size
      << ",\"rawHeaderHex\":" << json_string(bytes_to_hex(texture.dds.raw))
      << '}';
  if (texture.gnf.present) {
    out << ",\"gnf\":{"
        << "\"dataOffset\":" << texture.gnf.data_offset
        << ",\"rawSize\":" << texture.gnf.raw_size
        << ",\"dataFormat\":" << texture.gnf.data_format
        << ",\"numFormat\":" << texture.gnf.num_format
        << ",\"tileMode\":" << texture.gnf.tile_mode
        << ",\"type\":" << texture.gnf.type
        << ",\"pitch\":" << texture.gnf.pitch
        << ",\"pow2Pad\":" << (texture.gnf.pow2_pad ? "true" : "false")
        << ",\"tsharp\":" << dword_array_json(texture.gnf.tsharp) << '}';
  }
  out << ",\"derived\":{";
  out << "\"valid\":" << (texture.valid ? "true" : "false")
      << ",\"validationMessage\":" << json_string(texture.validation_message)
      << ",\"duplicateCount\":" << texture.duplicate_count
      << ",\"nameHashA\":" << json_string(texture.name_hash_a)
      << ",\"nameHashB\":" << json_string(texture.name_hash_b) << '}';
  out << ",\"supplemental\":";
  if (texture.has_supplemental) {
    out << '{'
        << "\"sourceCsv\":" << json_string(texture.supplemental.source_csv)
        << ",\"chunkId\":" << json_string(texture.supplemental.chunk_id)
        << ",\"type\":" << json_string(texture.supplemental.type)
        << ",\"size\":" << json_string(texture.supplemental.size)
        << ",\"debugSize\":" << json_string(texture.supplemental.debug_size)
        << ",\"comment\":" << json_string(texture.supplemental.comment)
        << ",\"textureHash\":" << json_string(texture.supplemental.texture_hash)
        << '}';
  } else {
    out << "null";
  }
  out << '}';
  return out.str();
}

std::string texture_csv_header() {
  return "id,name,wad,origin,wad_size,modified_utc,chunk_index,chunk_offset,"
         "payload_offset,"
         "dds_offset,aligned_end,type,subtype,declared_size,dds_size,wrapper_"
         "kind,wrapper_flags,"
         "wrapper_name,wrapper_unknown1,wrapper_unknown2,width,height,depth,"
         "mipmap_count,"
         "effective_mipmap_count,face_count,format,fourcc,dds_flags,pitch_or_"
         "linear_size,"
         "pixel_format_flags,rgb_bit_count,r_mask,g_mask,b_mask,a_mask,caps,"
         "caps2,caps3,caps4,"
         "expected_dds_size,valid,validation_message,duplicate_count,name_hash_"
         "a,name_hash_b,"
         "source_csv,source_comment,texture_hash,wrapper_raw_hex,dds_raw_"
         "header_hex";
}

std::vector<std::string> texture_fields(const TextureOccurrence &texture) {
  return {
      texture.id,
      texture.name,
      path_utf8(texture.wad_relative_path),
      texture.origin,
      std::to_string(texture.wad_file_size),
      texture.wad_modified_utc,
      std::to_string(texture.chunk_index),
      std::to_string(texture.chunk_offset),
      std::to_string(texture.payload_offset),
      std::to_string(texture.dds_offset),
      std::to_string(texture.aligned_end_offset),
      std::to_string(texture.chunk_type),
      std::to_string(texture.chunk_subtype),
      std::to_string(texture.declared_size),
      std::to_string(texture.dds_size),
      std::to_string(texture.wrapper.kind),
      std::to_string(texture.wrapper.flags),
      texture.wrapper.name,
      hex_value(texture.wrapper.unknown1),
      hex_value(texture.wrapper.unknown2),
      std::to_string(texture.dds.width),
      std::to_string(texture.dds.height),
      std::to_string(texture.dds.depth),
      std::to_string(texture.dds.mipmap_count),
      std::to_string(texture.effective_mip_count),
      std::to_string(texture.face_count),
      texture.format_name,
      hex_value(texture.dds.fourcc),
      hex_value(texture.dds.flags),
      std::to_string(texture.dds.pitch_or_linear_size),
      hex_value(texture.dds.pixel_format_flags),
      std::to_string(texture.dds.rgb_bit_count),
      hex_value(texture.dds.r_mask),
      hex_value(texture.dds.g_mask),
      hex_value(texture.dds.b_mask),
      hex_value(texture.dds.a_mask),
      hex_value(texture.dds.caps),
      hex_value(texture.dds.caps2),
      hex_value(texture.dds.caps3),
      hex_value(texture.dds.caps4),
      std::to_string(texture.expected_dds_size),
      texture.valid ? "true" : "false",
      texture.validation_message,
      std::to_string(texture.duplicate_count),
      texture.name_hash_a,
      texture.name_hash_b,
      texture.has_supplemental ? texture.supplemental.source_csv : "",
      texture.has_supplemental ? texture.supplemental.comment : "",
      texture.has_supplemental ? texture.supplemental.texture_hash : "",
      bytes_to_hex(texture.wrapper.raw),
      bytes_to_hex(texture.dds.raw),
  };
}

std::string texture_to_csv(const TextureOccurrence &texture) {
  const auto fields = texture_fields(texture);
  std::ostringstream output;
  for (std::size_t index = 0; index < fields.size(); ++index) {
    if (index) {
      output << ',';
    }
    output << csv_field(fields[index]);
  }
  return output.str();
}

std::string texture_tsv_header() {
  std::string header = texture_csv_header();
  std::replace(header.begin(), header.end(), ',', '\t');
  return header;
}

std::string texture_to_tsv(const TextureOccurrence &texture) {
  const auto fields = texture_fields(texture);
  std::ostringstream output;
  for (std::size_t index = 0; index < fields.size(); ++index) {
    if (index) {
      output << '\t';
    }
    output << tsv_field(fields[index]);
  }
  return output.str();
}

std::string texture_table_header() {
  return "ID                                             FORMAT  SIZE        "
         "DIMENSIONS  MIPS FACES NAME";
}

std::string texture_to_table(const TextureOccurrence &texture) {
  std::ostringstream output;
  output << std::left << std::setw(46) << texture.id.substr(0, 45) << ' '
         << std::setw(7) << texture.format_name << ' ' << std::right
         << std::setw(11) << texture.dds_size << ' ' << std::setw(5)
         << texture.dds.width << 'x' << std::left << std::setw(5)
         << texture.dds.height << ' ' << std::right << std::setw(4)
         << texture.effective_mip_count << ' ' << std::setw(5)
         << texture.face_count << ' ' << texture.name;
  return output.str();
}

} // namespace gowtex
