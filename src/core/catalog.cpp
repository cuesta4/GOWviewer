#include "core/catalog.h"
#include "core/gnf.h"

#include <Windows.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <type_traits>

namespace gowtex {
namespace {

constexpr std::uint32_t kDdsMagic = 0x20534444;
constexpr std::uint32_t kFourCcDxt1 = 0x31545844;
constexpr std::uint32_t kFourCcDxt5 = 0x35545844;
constexpr std::uint32_t kDdsCaps2Cubemap = 0x00000200;

template <typename T> T read_le(const std::byte *data) {
  static_assert(std::is_integral_v<T>);
  T value{};
  std::memcpy(&value, data, sizeof(T));
  if constexpr (std::endian::native == std::endian::big) {
    value = std::byteswap(value);
  }
  return value;
}

std::string fixed_string(const std::byte *data, std::size_t length) {
  std::size_t actual = 0;
  while (actual < length && data[actual] != std::byte{0}) {
    ++actual;
  }
  return std::string(reinterpret_cast<const char *>(data), actual);
}

std::uint64_t align16(std::uint64_t value) {
  return (value + 15u) & ~std::uint64_t{15u};
}

std::string file_time_utc(const std::filesystem::path &path) {
  WIN32_FILE_ATTRIBUTE_DATA attributes{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) {
    return {};
  }
  SYSTEMTIME utc{};
  if (!FileTimeToSystemTime(&attributes.ftLastWriteTime, &utc)) {
    return {};
  }
  char output[32]{};
  std::snprintf(output, sizeof(output), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute,
                utc.wSecond);
  return output;
}

std::string windows_error(const char *operation) {
  const DWORD code = GetLastError();
  return std::string(operation) + " failed with Win32 error " +
         std::to_string(code);
}

std::vector<std::string> parse_csv_line(const std::string &line) {
  std::vector<std::string> fields;
  std::string current;
  bool quoted = false;
  for (std::size_t index = 0; index < line.size(); ++index) {
    const char value = line[index];
    if (value == '"') {
      if (quoted && index + 1 < line.size() && line[index + 1] == '"') {
        current.push_back('"');
        ++index;
      } else {
        quoted = !quoted;
      }
    } else if (value == ',' && !quoted) {
      fields.push_back(std::move(current));
      current.clear();
    } else if (value != '\r') {
      current.push_back(value);
    }
  }
  fields.push_back(std::move(current));
  return fields;
}

std::string generic_relative(const std::filesystem::path &path) {
  const auto value = path.generic_u8string();
  return {reinterpret_cast<const char *>(value.data()), value.size()};
}

void parse_name_hashes(TextureOccurrence &texture) {
  if (texture.name.size() < 19 || texture.name.rfind("TX", 0) != 0) {
    return;
  }
  const auto dot = texture.name.find('.', 2);
  if (dot == std::string::npos) {
    return;
  }
  const auto second_dot = texture.name.find('.', dot + 1);
  texture.name_hash_a = texture.name.substr(2, dot - 2);
  texture.name_hash_b = texture.name.substr(
      dot + 1,
      (second_dot == std::string::npos ? texture.name.size() : second_dot) -
          dot - 1);
}

DdsMetadata parse_dds(std::span<const std::byte> input) {
  if (input.size() < 128 || read_le<std::uint32_t>(input.data()) != kDdsMagic) {
    throw std::runtime_error("missing DDS magic");
  }

  DdsMetadata result;
  std::memcpy(result.raw.data(), input.data(), result.raw.size());
  const std::byte *header = input.data() + 4;
  result.header_size = read_le<std::uint32_t>(header + 0);
  result.flags = read_le<std::uint32_t>(header + 4);
  result.height = read_le<std::uint32_t>(header + 8);
  result.width = read_le<std::uint32_t>(header + 12);
  result.pitch_or_linear_size = read_le<std::uint32_t>(header + 16);
  result.depth = read_le<std::uint32_t>(header + 20);
  result.mipmap_count = read_le<std::uint32_t>(header + 24);
  for (std::size_t index = 0; index < result.reserved1.size(); ++index) {
    result.reserved1[index] = read_le<std::uint32_t>(header + 28 + index * 4);
  }
  result.pixel_format_size = read_le<std::uint32_t>(header + 72);
  result.pixel_format_flags = read_le<std::uint32_t>(header + 76);
  result.fourcc = read_le<std::uint32_t>(header + 80);
  result.rgb_bit_count = read_le<std::uint32_t>(header + 84);
  result.r_mask = read_le<std::uint32_t>(header + 88);
  result.g_mask = read_le<std::uint32_t>(header + 92);
  result.b_mask = read_le<std::uint32_t>(header + 96);
  result.a_mask = read_le<std::uint32_t>(header + 100);
  result.caps = read_le<std::uint32_t>(header + 104);
  result.caps2 = read_le<std::uint32_t>(header + 108);
  result.caps3 = read_le<std::uint32_t>(header + 112);
  result.caps4 = read_le<std::uint32_t>(header + 116);
  result.reserved2 = read_le<std::uint32_t>(header + 120);
  return result;
}

TextureWrapperMetadata parse_wrapper(std::span<const std::byte> input) {
  if (input.size() < 76) {
    throw std::runtime_error("short texture wrapper");
  }
  TextureWrapperMetadata result;
  std::memcpy(result.raw.data(), input.data(), result.raw.size());
  result.kind = read_le<std::uint16_t>(input.data());
  result.flags = read_le<std::uint16_t>(input.data() + 2);
  result.name = fixed_string(input.data() + 4, 56);
  result.unknown1 = read_le<std::uint64_t>(input.data() + 60);
  result.unknown2 = read_le<std::uint64_t>(input.data() + 68);
  return result;
}

std::uint64_t expected_dds_size(const DdsMetadata &dds) {
  const std::uint32_t mip_count = std::max(1u, dds.mipmap_count);
  const std::uint32_t face_count =
      (dds.caps2 & kDdsCaps2Cubemap) != 0 ? 6u : 1u;
  std::uint64_t one_face = 0;
  std::uint32_t width = dds.width;
  std::uint32_t height = dds.height;
  for (std::uint32_t mip = 0; mip < mip_count; ++mip) {
    one_face += dds_mip_size(dds, width, height);
    width = std::max(1u, width / 2u);
    height = std::max(1u, height / 2u);
  }
  return 128u + one_face * face_count;
}

} // namespace

MappedFile::MappedFile(const std::filesystem::path &path) : path_(path) {
  HANDLE file = CreateFileW(
      path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    throw std::runtime_error(windows_error("CreateFileW"));
  }
  file_handle_ = file;

  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
      static_cast<unsigned long long>(size.QuadPart) >
          static_cast<unsigned long long>(
              std::numeric_limits<std::size_t>::max())) {
    CloseHandle(file);
    file_handle_ = nullptr;
    throw std::runtime_error(windows_error("GetFileSizeEx"));
  }
  size_ = static_cast<std::size_t>(size.QuadPart);
  if (size_ == 0) {
    return;
  }

  HANDLE mapping =
      CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (!mapping) {
    CloseHandle(file);
    file_handle_ = nullptr;
    throw std::runtime_error(windows_error("CreateFileMappingW"));
  }
  mapping_handle_ = mapping;
  data_ = static_cast<const std::byte *>(
      MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
  if (!data_) {
    CloseHandle(mapping);
    CloseHandle(file);
    mapping_handle_ = nullptr;
    file_handle_ = nullptr;
    throw std::runtime_error(windows_error("MapViewOfFile"));
  }
}

MappedFile::~MappedFile() {
  if (data_) {
    UnmapViewOfFile(data_);
  }
  if (mapping_handle_) {
    CloseHandle(static_cast<HANDLE>(mapping_handle_));
  }
  if (file_handle_) {
    CloseHandle(static_cast<HANDLE>(file_handle_));
  }
}

std::span<const std::byte> MappedFile::bytes() const noexcept {
  return {data_, size_};
}

const std::filesystem::path &MappedFile::path() const noexcept { return path_; }

std::string normalized_key(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) {
                   if (character == '\\') {
                     return '/';
                   }
                   return static_cast<char>(std::tolower(character));
                 });
  return value;
}

std::vector<WadDescriptor> enumerate_wads(const std::filesystem::path &root) {
  if (!std::filesystem::is_directory(root)) {
    throw std::runtime_error("input directory does not exist: " +
                             root.string());
  }
  std::vector<WadDescriptor> result;
  for (const auto &entry :
       std::filesystem::recursive_directory_iterator(root)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    const std::string extension =
        normalized_key(entry.path().extension().string());
    const bool archive =
        extension == ".dat" && is_resource_archive(entry.path());
    if (extension != ".wad" && !archive) {
      continue;
    }
    WadDescriptor descriptor;
    descriptor.absolute_path = entry.path();
    descriptor.relative_path = std::filesystem::relative(entry.path(), root);
    descriptor.file_size = entry.file_size();
    descriptor.modified_utc = file_time_utc(entry.path());
    const std::string relative =
        normalized_key(generic_relative(descriptor.relative_path));
    descriptor.origin = archive ? kResourceArchiveOrigin
                        : relative.rfind("original/", 0) == 0 ? "PS3 original"
                                                              : "PS4 remaster";
    result.push_back(std::move(descriptor));
  }
  std::sort(result.begin(), result.end(),
            [](const WadDescriptor &left, const WadDescriptor &right) {
              return normalized_key(generic_relative(left.relative_path)) <
                     normalized_key(generic_relative(right.relative_path));
            });
  return result;
}

SupplementalMetadataMap
load_supplemental_metadata(const std::filesystem::path &root) {
  SupplementalMetadataMap result;
  if (!std::filesystem::is_directory(root)) {
    return result;
  }
  for (const auto &entry :
       std::filesystem::recursive_directory_iterator(root)) {
    if (!entry.is_regular_file() ||
        normalized_key(entry.path().extension().string()) != ".csv") {
      continue;
    }
    std::ifstream input(entry.path(), std::ios::binary);
    std::string line;
    if (!std::getline(input, line)) {
      continue;
    }
    while (std::getline(input, line)) {
      const auto fields = parse_csv_line(line);
      if (fields.size() < 3 || normalized_key(fields[1]) != "texture" ||
          fields[2].empty()) {
        continue;
      }
      SupplementalCsvMetadata metadata;
      metadata.source_csv =
          generic_relative(std::filesystem::relative(entry.path(), root));
      metadata.chunk_id = fields.size() > 0 ? fields[0] : "";
      metadata.type = fields.size() > 1 ? fields[1] : "";
      metadata.size = fields.size() > 3 ? fields[3] : "";
      metadata.debug_size = fields.size() > 4 ? fields[4] : "";
      metadata.comment = fields.size() > 5 ? fields[5] : "";
      metadata.texture_hash = fields.size() > 6 ? fields[6] : "";
      result.try_emplace(normalized_key(fields[2]), std::move(metadata));
    }
  }
  return result;
}

WadScanResult scan_wad(const WadDescriptor &wad,
                       const SupplementalMetadataMap &supplemental) {
  WadScanResult result;
  result.wad = wad;
  try {
    MappedFile mapping(wad.absolute_path);
    const auto input = mapping.bytes();
    if (wad.origin == kResourceArchiveOrigin) {
      scan_resource_archive(input, result);
      return result;
    }
    std::uint64_t offset = 0;
    std::uint64_t index = 0;
    while (offset + 64u <= input.size()) {
      const std::byte *header = input.data() + offset;
      const std::uint16_t type = read_le<std::uint16_t>(header);
      const std::uint16_t subtype = read_le<std::uint16_t>(header + 2);
      const std::uint32_t declared_size = read_le<std::uint32_t>(header + 4);
      const std::string name = fixed_string(header + 8, 56);
      const std::uint64_t payload_size =
          type == 0 && name == "EntityCount" ? 0u : declared_size;
      if (payload_size > input.size() - offset - 64u) {
        std::ostringstream message;
        message << "entry " << index << " at 0x" << std::hex << offset
                << " overruns file (size " << std::dec << payload_size << ')';
        result.errors.push_back(message.str());
        break;
      }

      const std::uint64_t payload_offset = offset + 64u;
      if (payload_size >= 204u &&
          read_le<std::uint32_t>(input.data() + payload_offset + 76u) ==
              kDdsMagic) {
        TextureOccurrence texture;
        texture.wad_absolute_path = wad.absolute_path;
        texture.wad_relative_path = wad.relative_path;
        texture.wad_file_size = wad.file_size;
        texture.wad_modified_utc = wad.modified_utc;
        texture.origin = wad.origin;
        texture.chunk_index = index;
        texture.chunk_offset = offset;
        texture.payload_offset = payload_offset;
        texture.dds_offset = payload_offset + 76u;
        texture.declared_size = declared_size;
        texture.dds_size = payload_size - 76u;
        texture.aligned_end_offset = align16(offset + 64u + payload_size);
        texture.chunk_type = type;
        texture.chunk_subtype = subtype;
        texture.name = name;
        texture.id =
            generic_relative(wad.relative_path) + ":" + std::to_string(index);
        texture.wrapper = parse_wrapper(input.subspan(payload_offset, 76));
        texture.dds =
            parse_dds(input.subspan(texture.dds_offset, texture.dds_size));
        texture.format_name = dds_format_name(texture.dds);
        texture.effective_mip_count = std::max(1u, texture.dds.mipmap_count);
        texture.face_count =
            (texture.dds.caps2 & kDdsCaps2Cubemap) != 0 ? 6u : 1u;
        texture.expected_dds_size = expected_dds_size(texture.dds);
        texture.valid = texture.dds.header_size == 124 &&
                        texture.dds.pixel_format_size == 32 &&
                        texture.dds.width > 0 && texture.dds.height > 0 &&
                        texture.format_name != "UNKNOWN" &&
                        texture.dds_size >= texture.expected_dds_size;
        if (texture.dds.header_size != 124) {
          texture.validation_message = "DDS header size is not 124";
        } else if (texture.dds.pixel_format_size != 32) {
          texture.validation_message = "DDS pixel format size is not 32";
        } else if (texture.format_name == "UNKNOWN") {
          texture.validation_message = "unsupported DDS pixel format";
        } else if (texture.dds_size < texture.expected_dds_size) {
          texture.validation_message =
              "DDS payload is shorter than calculated layout";
        } else {
          texture.validation_message = "ok";
        }
        parse_name_hashes(texture);
        if (const auto found = supplemental.find(normalized_key(texture.name));
            found != supplemental.end()) {
          texture.supplemental = found->second;
          texture.has_supplemental = true;
        }
        result.textures.push_back(std::move(texture));
      }

      offset = align16(offset + 64u + payload_size);
      ++index;
    }
    result.chunk_count = index;
    if (offset != input.size()) {
      result.errors.push_back(
          "trailing bytes at offset " + std::to_string(offset) + ": " +
          std::to_string(input.size() -
                         std::min<std::uint64_t>(offset, input.size())));
    }
    std::unordered_map<std::string, std::size_t> local_counts;
    for (const auto &texture : result.textures) {
      ++local_counts[normalized_key(texture.name)];
    }
    for (auto &texture : result.textures) {
      texture.duplicate_count = local_counts[normalized_key(texture.name)];
    }
  } catch (const std::exception &exception) {
    result.errors.push_back(exception.what());
  }
  return result;
}

Catalog scan_catalog(const std::filesystem::path &root) {
  Catalog catalog;
  catalog.root = root;
  catalog.wads = enumerate_wads(root);
  const auto supplemental = load_supplemental_metadata(root);
  for (const auto &wad : catalog.wads) {
    auto scanned = scan_wad(wad, supplemental);
    catalog.chunk_count += scanned.chunk_count;
    for (auto &error : scanned.errors) {
      catalog.errors.push_back(generic_relative(wad.relative_path) + ": " +
                               error);
    }
    std::move(scanned.textures.begin(), scanned.textures.end(),
              std::back_inserter(catalog.textures));
  }

  std::unordered_map<std::string, std::size_t> counts;
  for (const auto &texture : catalog.textures) {
    ++counts[normalized_key(texture.name)];
  }
  for (auto &texture : catalog.textures) {
    texture.duplicate_count = counts[normalized_key(texture.name)];
  }
  return catalog;
}

std::string dds_format_name(const DdsMetadata &dds) {
  if (dds.fourcc == kFourCcDxt1 && (dds.pixel_format_flags & 0x4u) != 0) {
    return "DXT1";
  }
  if (dds.fourcc == kFourCcDxt5 && (dds.pixel_format_flags & 0x4u) != 0) {
    return "DXT5";
  }
  if (dds.rgb_bit_count == 32 && dds.r_mask == 0x000000ff &&
      dds.g_mask == 0x0000ff00 && dds.b_mask == 0x00ff0000 &&
      dds.a_mask == 0xff000000) {
    return "RGBA8";
  }
  if (dds.rgb_bit_count == 8 && dds.a_mask == 0x000000ff) {
    return "A8";
  }
  return "UNKNOWN";
}

std::uint64_t dds_mip_size(const DdsMetadata &dds, std::uint32_t width,
                           std::uint32_t height) {
  width = std::max(1u, width);
  height = std::max(1u, height);
  if (dds_format_name(dds) == "DXT1") {
    return std::uint64_t{std::max(1u, (width + 3u) / 4u)} *
           std::max(1u, (height + 3u) / 4u) * 8u;
  }
  if (dds_format_name(dds) == "DXT5") {
    return std::uint64_t{std::max(1u, (width + 3u) / 4u)} *
           std::max(1u, (height + 3u) / 4u) * 16u;
  }
  if (dds_format_name(dds) == "RGBA8") {
    return std::uint64_t{width} * height * 4u;
  }
  if (dds_format_name(dds) == "A8") {
    return std::uint64_t{width} * height;
  }
  return 0;
}

std::string bytes_to_hex(std::span<const std::uint8_t> bytes) {
  static constexpr char digits[] = "0123456789ABCDEF";
  std::string result;
  result.resize(bytes.size() * 2);
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    result[index * 2] = digits[bytes[index] >> 4u];
    result[index * 2 + 1] = digits[bytes[index] & 0x0fu];
  }
  return result;
}

} // namespace gowtex
