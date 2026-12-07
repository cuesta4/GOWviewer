#include "core/dump.h"

#include "core/gnf.h"
#include "core/metadata_output.h"

#include <DirectXTex.h>
#include <Windows.h>
#include <wincodec.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace gowtex {
namespace {

struct OutputSet {
  const TextureOccurrence *texture{};
  std::filesystem::path directory;
  std::filesystem::path dds;
  std::filesystem::path json;
  std::vector<std::filesystem::path> pngs;
};

std::wstring sanitize(std::wstring value) {
  static constexpr wchar_t invalid[] = L"<>:\"/\\|?*";
  for (wchar_t &character : value) {
    if (character < 32 || std::wcschr(invalid, character)) {
      character = L'_';
    }
  }
  while (!value.empty() && (value.back() == L'.' || value.back() == L' ')) {
    value.pop_back();
  }
  return value.empty() ? L"unnamed" : value;
}

std::filesystem::path relative_wad_directory(const TextureOccurrence &texture) {
  std::filesystem::path relative = texture.wad_relative_path;
  const auto parent = relative.parent_path();
  return parent / sanitize(relative.stem().wstring());
}

std::filesystem::path temp_path(const std::filesystem::path &final_path) {
  return final_path.wstring() + L".tmp-" +
         std::to_wstring(GetCurrentProcessId());
}

void commit_temp(const std::filesystem::path &temporary,
                 const std::filesystem::path &final_path, bool overwrite) {
  std::error_code error;
  if (overwrite && std::filesystem::exists(final_path)) {
    std::filesystem::remove(final_path, error);
    if (error) {
      throw std::runtime_error("cannot replace output: " + final_path.string());
    }
  }
  std::filesystem::rename(temporary, final_path, error);
  if (error) {
    std::filesystem::remove(temporary);
    throw std::runtime_error("cannot commit output: " + final_path.string());
  }
}

void atomic_write(const std::filesystem::path &path,
                  std::span<const std::byte> bytes, bool overwrite) {
  const auto temporary = temp_path(path);
  {
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
      throw std::runtime_error("cannot create output: " + temporary.string());
    }
    output.write(reinterpret_cast<const char *>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    if (!output) {
      output.close();
      std::filesystem::remove(temporary);
      throw std::runtime_error("failed writing output: " + temporary.string());
    }
  }
  commit_temp(temporary, path, overwrite);
}

void atomic_write_text(const std::filesystem::path &path,
                       const std::string &text, bool overwrite) {
  atomic_write(path,
               {reinterpret_cast<const std::byte *>(text.data()), text.size()},
               overwrite);
}

std::string hresult_text(HRESULT result) {
  std::ostringstream output;
  output << "HRESULT 0x" << std::uppercase << std::hex
         << static_cast<unsigned long>(result);
  return output.str();
}

OutputSet make_output_set(const TextureOccurrence &texture,
                          const DumpOptions &options) {
  OutputSet output;
  output.texture = &texture;
  std::wstring name =
      sanitize(std::filesystem::path(texture.name).stem().wstring());
  output.directory = options.output_directory /
                     relative_wad_directory(texture) /
                     (std::to_wstring(texture.chunk_index) + L"_" + name);
  output.dds = output.directory / (name + L".dds");
  output.json = output.directory / L"metadata.json";
  if (texture.face_count == 6) {
    static constexpr const wchar_t *faces[] = {L"px", L"nx", L"py",
                                               L"ny", L"pz", L"nz"};
    for (const wchar_t *face : faces) {
      output.pngs.push_back(output.directory / (name + L"_" + face + L".png"));
    }
  } else {
    output.pngs.push_back(output.directory / (name + L".png"));
  }
  return output;
}

void check_collisions(const std::vector<OutputSet> &sets,
                      const DumpOptions &options) {
  if (options.overwrite) {
    return;
  }
  for (const auto &set : sets) {
    std::vector<std::filesystem::path> paths;
    if (options.write_dds)
      paths.push_back(set.dds);
    if (options.write_json)
      paths.push_back(set.json);
    if (options.write_png)
      paths.insert(paths.end(), set.pngs.begin(), set.pngs.end());
    for (const auto &path : paths) {
      if (std::filesystem::exists(path)) {
        throw std::runtime_error("output already exists (use --overwrite): " +
                                 path.string());
      }
    }
  }
}

void write_pngs(const OutputSet &output, std::span<const std::byte> dds_bytes,
                bool overwrite) {
  DirectX::TexMetadata metadata{};
  DirectX::ScratchImage loaded;
  HRESULT result =
      DirectX::LoadFromDDSMemory(dds_bytes.data(), dds_bytes.size(),
                                 DirectX::DDS_FLAGS_NONE, &metadata, loaded);
  if (FAILED(result)) {
    throw std::runtime_error("DirectXTex DDS load failed: " +
                             hresult_text(result));
  }

  const DirectX::ScratchImage *rgba = &loaded;
  DirectX::ScratchImage converted;
  if (DirectX::IsCompressed(metadata.format)) {
    result = DirectX::Decompress(loaded.GetImages(), loaded.GetImageCount(),
                                 loaded.GetMetadata(),
                                 DXGI_FORMAT_R8G8B8A8_UNORM, converted);
    if (FAILED(result)) {
      throw std::runtime_error("DirectXTex decompression failed: " +
                               hresult_text(result));
    }
    rgba = &converted;
  } else if (metadata.format != DXGI_FORMAT_R8G8B8A8_UNORM) {
    result = DirectX::Convert(loaded.GetImages(), loaded.GetImageCount(),
                              loaded.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM,
                              DirectX::TEX_FILTER_DEFAULT,
                              DirectX::TEX_THRESHOLD_DEFAULT, converted);
    if (FAILED(result)) {
      throw std::runtime_error("DirectXTex conversion failed: " +
                               hresult_text(result));
    }
    rgba = &converted;
  }

  const std::size_t faces =
      std::min<std::size_t>(output.pngs.size(), rgba->GetMetadata().arraySize);
  for (std::size_t face = 0; face < faces; ++face) {
    const DirectX::Image *image = rgba->GetImage(0, face, 0);
    if (!image) {
      throw std::runtime_error("DirectXTex returned no mip-0 image for face " +
                               std::to_string(face));
    }
    const auto temporary = temp_path(output.pngs[face]);
    result = DirectX::SaveToWICFile(*image, DirectX::WIC_FLAGS_NONE,
                                    GUID_ContainerFormatPng, temporary.c_str());
    if (FAILED(result)) {
      std::filesystem::remove(temporary);
      throw std::runtime_error("PNG encoding failed: " + hresult_text(result));
    }
    commit_temp(temporary, output.pngs[face], overwrite);
  }
}

} // namespace

DumpResult dump_textures(const std::vector<const TextureOccurrence *> &textures,
                         const DumpOptions &options) {
  DumpResult result;
  if (textures.empty()) {
    result.errors.push_back("no textures matched the selector");
    return result;
  }
  if (options.output_directory.empty()) {
    result.errors.push_back("output directory is required");
    return result;
  }

  std::vector<OutputSet> outputs;
  outputs.reserve(textures.size());
  for (const auto *texture : textures) {
    outputs.push_back(make_output_set(*texture, options));
  }
  try {
    check_collisions(outputs, options);
  } catch (const std::exception &exception) {
    result.errors.push_back(exception.what());
    return result;
  }

  const HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool uninitialize_com = SUCCEEDED(com_result);
  std::unordered_map<std::wstring, std::shared_ptr<MappedFile>> mappings;

  for (const auto &output : outputs) {
    try {
      std::filesystem::create_directories(output.directory);
      const std::wstring mapping_key =
          output.texture->wad_absolute_path.lexically_normal().wstring();
      auto &mapping = mappings[mapping_key];
      if (!mapping) {
        mapping =
            std::make_shared<MappedFile>(output.texture->wad_absolute_path);
      }
      const auto bytes = mapping->bytes();
      std::vector<std::byte> converted;
      std::span<const std::byte> dds_bytes;
      if (output.texture->gnf.present) {
        converted = gnf_to_dds(*output.texture, bytes);
        dds_bytes = converted;
      } else {
        if (output.texture->dds_offset > bytes.size() ||
            output.texture->dds_size >
                bytes.size() - output.texture->dds_offset) {
          throw std::runtime_error("DDS range is outside the source WAD");
        }
        dds_bytes =
            bytes.subspan(static_cast<std::size_t>(output.texture->dds_offset),
                          static_cast<std::size_t>(output.texture->dds_size));
      }
      if (options.write_dds) {
        atomic_write(output.dds, dds_bytes, options.overwrite);
        ++result.files_written;
      }
      if (options.write_json) {
        atomic_write_text(output.json,
                          texture_to_json(*output.texture, true) + "\n",
                          options.overwrite);
        ++result.files_written;
      }
      if (options.write_png) {
        write_pngs(output, dds_bytes, options.overwrite);
        result.files_written += output.pngs.size();
      }
      ++result.textures_processed;
    } catch (const std::exception &exception) {
      result.errors.push_back(output.texture->id + ": " + exception.what());
    }
  }

  if (uninitialize_com) {
    CoUninitialize();
  }
  return result;
}

} // namespace gowtex
