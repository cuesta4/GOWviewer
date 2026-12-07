#include "core/catalog.h"
#include "core/dump.h"

#include <Windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

template <typename T>
void put(std::vector<std::byte> &data, std::size_t offset, T value) {
  if (data.size() < offset + sizeof(T))
    data.resize(offset + sizeof(T));
  std::memcpy(data.data() + offset, &value, sizeof(T));
}

void put_name(std::vector<std::byte> &data, std::size_t offset,
              std::size_t length, const std::string &name) {
  const auto count = std::min(length, name.size());
  std::memcpy(data.data() + offset, name.data(), count);
}

std::vector<std::byte> make_dds() {
  std::vector<std::byte> dds(136);
  put<std::uint32_t>(dds, 0, 0x20534444);
  put<std::uint32_t>(dds, 4, 124);
  put<std::uint32_t>(dds, 8, 0x00081007);
  put<std::uint32_t>(dds, 12, 4);
  put<std::uint32_t>(dds, 16, 4);
  put<std::uint32_t>(dds, 76, 32);
  put<std::uint32_t>(dds, 80, 4);
  put<std::uint32_t>(dds, 84, 0x31545844);
  put<std::uint32_t>(dds, 108, 0x1000);
  return dds;
}

void append_record(std::vector<std::byte> &wad, std::uint16_t type,
                   std::uint16_t subtype, std::uint32_t declared_size,
                   const std::string &name,
                   const std::vector<std::byte> &payload = {}) {
  const std::size_t start = wad.size();
  wad.resize(start + 64);
  put<std::uint16_t>(wad, start, type);
  put<std::uint16_t>(wad, start + 2, subtype);
  put<std::uint32_t>(wad, start + 4, declared_size);
  put_name(wad, start + 8, 56, name);
  wad.insert(wad.end(), payload.begin(), payload.end());
  while ((wad.size() & 15u) != 0)
    wad.push_back(std::byte{0});
}

std::vector<std::byte> make_test_wad() {
  std::vector<std::byte> wad;
  append_record(wad, 20, 0, 0, "WAD_TEST");
  append_record(wad, 0, 0, 123, "EntityCount");

  const std::string name = "TX12345678.ABCDEF01.dds";
  std::vector<std::byte> payload(76);
  put<std::uint16_t>(payload, 0, 7);
  put<std::uint16_t>(payload, 2, 1);
  put_name(payload, 4, 56, name);
  put<std::uint64_t>(payload, 60, 0xffffffffffffffffull);
  const auto dds = make_dds();
  payload.insert(payload.end(), dds.begin(), dds.end());
  append_record(wad, 1, 13, static_cast<std::uint32_t>(payload.size()), name,
                payload);
  return wad;
}

void require(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}

std::filesystem::path unique_temp() {
  return std::filesystem::temp_directory_path() /
         (L"gowtex-tests-" + std::to_wstring(GetCurrentProcessId()));
}

void test_synthetic_parser_and_dump() {
  const auto root = unique_temp();
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);
  const auto path = root / L"TEST.WAD";
  const auto bytes = make_test_wad();
  {
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char *>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }

  const auto descriptors = gowtex::enumerate_wads(root);
  require(descriptors.size() == 1, "expected one WAD");
  const auto result = gowtex::scan_wad(descriptors.front());
  require(result.errors.empty(), "synthetic WAD should parse cleanly");
  require(result.chunk_count == 3,
          "EntityCount must not be treated as payload bytes");
  require(result.textures.size() == 1, "expected one synthetic texture");
  const auto &texture = result.textures.front();
  require(texture.format_name == "DXT1", "expected DXT1");
  require(texture.dds.width == 4 && texture.dds.height == 4,
          "expected 4x4 DDS");
  require(texture.dds_size == 136, "unexpected DDS size");
  require(texture.expected_dds_size == 136, "unexpected calculated DDS size");
  require(texture.valid, "synthetic DDS should validate");

  gowtex::DumpOptions options;
  options.output_directory = root / L"dump";
  options.write_png = false;
  const std::vector<const gowtex::TextureOccurrence *> selected{&texture};
  const auto dumped = gowtex::dump_textures(selected, options);
  require(dumped.errors.empty(), "DDS/JSON dump should succeed");
  require(dumped.files_written == 2, "expected DDS and JSON files");

  const auto collision = gowtex::dump_textures(selected, options);
  require(!collision.errors.empty(), "collision should be refused");
  std::filesystem::remove_all(root);
}

void test_real_dataset_if_available() {
  const std::filesystem::path root = gowtex::kDefaultInputPath;
  if (!std::filesystem::is_directory(root)) {
    std::cout << "Real dataset not present; integration baseline skipped.\n";
    return;
  }
  const auto catalog = gowtex::scan_catalog(root);
  require(catalog.errors.empty(), "real dataset contains parser errors");
  require(catalog.wads.size() == 410, "real dataset WAD count changed");
  require(catalog.chunk_count == 1265896, "real dataset chunk count changed");
  require(catalog.textures.size() == 25219,
          "real dataset texture count changed");
  std::size_t cubemaps = 0;
  std::set<std::string> names;
  std::size_t dxt1 = 0;
  std::size_t dxt5 = 0;
  std::size_t rgba8 = 0;
  std::size_t a8 = 0;
  for (const auto &texture : catalog.textures) {
    if (texture.face_count == 6)
      ++cubemaps;
    names.insert(gowtex::normalized_key(texture.name));
    if (texture.format_name == "DXT1")
      ++dxt1;
    else if (texture.format_name == "DXT5")
      ++dxt5;
    else if (texture.format_name == "RGBA8")
      ++rgba8;
    else if (texture.format_name == "A8")
      ++a8;
  }
  require(cubemaps == 666, "real dataset cubemap count changed");
  require(names.size() == 8649, "real dataset unique-name count changed");
  require(dxt1 == 14999 && dxt5 == 10035 && rgba8 == 155 && a8 == 30,
          "real dataset texture format distribution changed");
}

} // namespace

int main() {
  try {
    test_synthetic_parser_and_dump();
    test_real_dataset_if_available();
    std::cout << "All tests passed.\n";
    return 0;
  } catch (const std::exception &exception) {
    std::cerr << "Test failure: " << exception.what() << '\n';
    return 1;
  }
}
