#pragma once

#include "core/catalog.h"

#include <filesystem>
#include <string>
#include <vector>

namespace gowtex {

struct DumpOptions {
  std::filesystem::path output_directory;
  bool write_dds{true};
  bool write_png{true};
  bool write_json{true};
  bool overwrite{};
};

struct DumpResult {
  std::size_t textures_processed{};
  std::size_t files_written{};
  std::vector<std::string> errors;
};

[[nodiscard]] DumpResult
dump_textures(const std::vector<const TextureOccurrence *> &textures,
              const DumpOptions &options);

} // namespace gowtex
