#include "core/catalog.h"
#include "core/dump.h"
#include "core/gnf.h"
#include "core/metadata_output.h"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM,
                                                             LPARAM);

namespace {

constexpr std::size_t kVramBudget = 512ull * 1024ull * 1024ull;

std::string path_utf8(const std::filesystem::path &path) {
  const auto value = path.generic_u8string();
  return {reinterpret_cast<const char *>(value.data()), value.size()};
}

std::string lower(std::string value) {
  return gowtex::normalized_key(std::move(value));
}

std::filesystem::path executable_directory() {
  std::wstring buffer(MAX_PATH, L'\0');
  DWORD size = 0;
  for (;;) {
    size = GetModuleFileNameW(nullptr, buffer.data(),
                              static_cast<DWORD>(buffer.size()));
    if (size == 0)
      return std::filesystem::current_path();
    if (size < buffer.size() - 1)
      break;
    buffer.resize(buffer.size() * 2, L'\0');
  }
  buffer.resize(size);
  return std::filesystem::path(buffer).parent_path();
}

ImVec2 offset(ImVec2 value, float x, float y) {
  return ImVec2(value.x + x, value.y + y);
}

class PriorityPool {
public:
  using Function = std::function<void(std::stop_token)>;

  PriorityPool() {
    const unsigned available = std::thread::hardware_concurrency();
    const unsigned count =
        std::clamp(available > 1 ? available - 1 : 2u, 2u, 8u);
    for (unsigned index = 0; index < count; ++index) {
      workers_.emplace_back([this](std::stop_token token) { worker(token); });
    }
  }

  ~PriorityPool() { shutdown(); }

  void shutdown() {
    if (shutdown_.exchange(true))
      return;
    for (auto &worker : workers_)
      worker.request_stop();
    condition_.notify_all();
    workers_.clear();
    std::lock_guard lock(mutex_);
    while (!queue_.empty())
      queue_.pop();
  }

  std::uint64_t next_generation() {
    const auto value = generation_.fetch_add(1) + 1;
    {
      std::lock_guard lock(mutex_);
      while (!queue_.empty())
        queue_.pop();
    }
    condition_.notify_all();
    return value;
  }

  [[nodiscard]] std::uint64_t generation() const { return generation_.load(); }

  void submit(int priority, std::uint64_t generation, Function function) {
    {
      std::lock_guard lock(mutex_);
      queue_.push(Work{priority, sequence_++, generation, std::move(function)});
    }
    condition_.notify_one();
  }

private:
  struct Work {
    int priority{};
    std::uint64_t sequence{};
    std::uint64_t generation{};
    Function function;
  };
  struct Compare {
    bool operator()(const Work &left, const Work &right) const {
      if (left.priority != right.priority)
        return left.priority > right.priority;
      return left.sequence > right.sequence;
    }
  };

  void worker(std::stop_token token) {
    while (!token.stop_requested()) {
      Work work;
      {
        std::unique_lock lock(mutex_);
        condition_.wait(lock, token, [&] { return !queue_.empty(); });
        if (token.stop_requested())
          return;
        work = queue_.top();
        queue_.pop();
      }
      if (work.generation != generation_.load())
        continue;
      work.function(token);
    }
  }

  std::atomic<std::uint64_t> generation_{1};
  std::atomic<bool> shutdown_{};
  std::uint64_t sequence_{};
  std::mutex mutex_;
  std::condition_variable_any condition_;
  std::priority_queue<Work, std::vector<Work>, Compare> queue_;
  std::vector<std::jthread> workers_;
};

struct WadSession {
  std::uint64_t generation{};
  gowtex::WadScanResult scan;
  std::shared_ptr<gowtex::MappedFile> mapping;
};

struct MipPayload {
  std::uint64_t generation{};
  std::size_t texture_index{};
  std::uint32_t face{};
  std::uint32_t mip{};
  std::uint32_t width{};
  std::uint32_t height{};
  std::uint32_t row_pitch{};
  DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
  bool preview{};
  std::vector<std::byte> data;
  std::string error;
};

struct GpuImage {
  ComPtr<ID3D11ShaderResourceView> view;
  std::uint32_t width{};
  std::uint32_t height{};
  std::size_t bytes{};
  std::uint64_t last_used{};
};

struct ThumbState {
  bool queued{};
  bool failed{};
  std::string error;
  GpuImage image;
};

std::uint64_t face_chain_size(const gowtex::TextureOccurrence &texture) {
  std::uint64_t size = 0;
  std::uint32_t width = texture.dds.width;
  std::uint32_t height = texture.dds.height;
  for (std::uint32_t mip = 0; mip < texture.effective_mip_count; ++mip) {
    size += gowtex::dds_mip_size(texture.dds, width, height);
    width = std::max(1u, width / 2u);
    height = std::max(1u, height / 2u);
  }
  return size;
}

std::uint32_t choose_thumbnail_mip(const gowtex::TextureOccurrence &texture,
                                   std::uint32_t target) {
  std::uint32_t mip = 0;
  std::uint32_t width = texture.dds.width;
  std::uint32_t height = texture.dds.height;
  while (mip + 1 < texture.effective_mip_count) {
    const std::uint32_t next_width = std::max(1u, width / 2u);
    const std::uint32_t next_height = std::max(1u, height / 2u);
    if (std::max(next_width, next_height) < target)
      break;
    width = next_width;
    height = next_height;
    ++mip;
  }
  return mip;
}

MipPayload read_mip(const WadSession &session, std::size_t texture_index,
                    std::uint32_t face, std::uint32_t mip, bool preview) {
  MipPayload output;
  output.generation = session.generation;
  output.texture_index = texture_index;
  output.face = face;
  output.mip = mip;
  output.preview = preview;
  if (texture_index >= session.scan.textures.size()) {
    output.error = "invalid texture index";
    return output;
  }
  const auto &texture = session.scan.textures[texture_index];
  face = std::min(face, texture.face_count - 1u);
  mip = std::min(mip, texture.effective_mip_count - 1u);
  output.face = face;
  output.mip = mip;

  if (texture.gnf.present) {
    try {
      const auto payload =
          gowtex::inflate_payload(texture, session.mapping->bytes());
      auto image = gowtex::gnf_mip(texture, payload, face, mip);
      output.width = image.width;
      output.height = image.height;
      output.row_pitch = image.row_pitch;
      output.format = image.format;
      output.data = std::move(image.data);
    } catch (const std::exception &exception) {
      output.error = exception.what();
    }
    return output;
  }

  std::uint64_t relative = 128u + face_chain_size(texture) * face;
  std::uint32_t width = texture.dds.width;
  std::uint32_t height = texture.dds.height;
  for (std::uint32_t current = 0; current < mip; ++current) {
    relative += gowtex::dds_mip_size(texture.dds, width, height);
    width = std::max(1u, width / 2u);
    height = std::max(1u, height / 2u);
  }
  const std::uint64_t size = gowtex::dds_mip_size(texture.dds, width, height);
  const auto bytes = session.mapping->bytes();
  const std::uint64_t absolute = texture.dds_offset + relative;
  if (absolute > bytes.size() || size > bytes.size() - absolute) {
    output.error = "mip range exceeds WAD";
    return output;
  }

  output.width = width;
  output.height = height;
  if (texture.format_name == "DXT1") {
    output.format = DXGI_FORMAT_BC1_UNORM;
    output.row_pitch = std::max(1u, (width + 3u) / 4u) * 8u;
    output.data.assign(bytes.begin() + absolute,
                       bytes.begin() + absolute + size);
  } else if (texture.format_name == "DXT5") {
    output.format = DXGI_FORMAT_BC3_UNORM;
    output.row_pitch = std::max(1u, (width + 3u) / 4u) * 16u;
    output.data.assign(bytes.begin() + absolute,
                       bytes.begin() + absolute + size);
  } else if (texture.format_name == "RGBA8") {
    output.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    output.row_pitch = width * 4u;
    output.data.assign(bytes.begin() + absolute,
                       bytes.begin() + absolute + size);
  } else if (texture.format_name == "A8") {
    output.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    output.row_pitch = width * 4u;
    output.data.resize(static_cast<std::size_t>(width) * height * 4u);
    const auto *source =
        reinterpret_cast<const std::uint8_t *>(bytes.data() + absolute);
    auto *destination = reinterpret_cast<std::uint8_t *>(output.data.data());
    for (std::size_t index = 0;
         index < static_cast<std::size_t>(width) * height; ++index) {
      destination[index * 4] = 255;
      destination[index * 4 + 1] = 255;
      destination[index * 4 + 2] = 255;
      destination[index * 4 + 3] = source[index];
    }
  } else {
    output.error = "unsupported GPU format";
  }
  return output;
}

class Application {
public:
  explicit Application(ID3D11Device *device) : device_(device) {
    input_path_ = gowtex::kDefaultInputPath;
    start_enumeration(input_path_);
  }

  ~Application() { pool_.shutdown(); }

  void render() {
    ++frame_;
    consume_completions();

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin("GOW Texture Viewer", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings);

    render_toolbar();
    ImGui::Separator();
    const float inspector_width = 390.0f;
    ImGui::BeginChild("WADs", ImVec2(280, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);
    render_wad_list();
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("Gallery", ImVec2(-inspector_width, 0),
                      ImGuiChildFlags_Borders);
    render_gallery();
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("Inspector", ImVec2(0, 0), ImGuiChildFlags_Borders);
    render_inspector();
    ImGui::EndChild();
    ImGui::End();
  }

private:
  struct EnumerateCompletion {
    std::uint64_t generation{};
    std::filesystem::path root;
    std::vector<gowtex::WadDescriptor> wads;
    gowtex::SupplementalMetadataMap supplemental;
    std::string error;
  };
  struct GlobalCompletion {
    std::uint64_t generation{};
    std::shared_ptr<gowtex::Catalog> catalog;
    std::string error;
  };

  void start_enumeration(const std::filesystem::path &root) {
    const auto generation = pool_.next_generation();
    session_.reset();
    global_catalog_.reset();
    wads_.clear();
    selected_wad_ = -1;
    status_ = "Enumerating WADs...";
    pool_.submit(0, generation, [this, root, generation](std::stop_token) {
      EnumerateCompletion completion;
      completion.generation = generation;
      completion.root = root;
      try {
        completion.wads = gowtex::enumerate_wads(root);
        completion.supplemental = gowtex::load_supplemental_metadata(root);
      } catch (const std::exception &exception) {
        completion.error = exception.what();
      }
      std::lock_guard lock(completion_mutex_);
      enumerate_completion_ = std::move(completion);
    });
  }

  void select_wad(int index) {
    if (index < 0 || index >= static_cast<int>(wads_.size()))
      return;
    selected_wad_ = index;
    selected_texture_ = -1;
    release_gpu_cache();
    session_.reset();
    const auto generation = pool_.next_generation();
    const auto wad = wads_[static_cast<std::size_t>(index)];
    status_ = "Indexing " + path_utf8(wad.relative_path) + "...";
    pool_.submit(0, generation, [this, wad, generation](std::stop_token) {
      try {
        auto loaded = std::make_shared<WadSession>();
        loaded->generation = generation;
        loaded->mapping =
            std::make_shared<gowtex::MappedFile>(wad.absolute_path);
        loaded->scan = gowtex::scan_wad(wad, supplemental_);
        std::lock_guard lock(completion_mutex_);
        wad_completion_ = std::move(loaded);
      } catch (const std::exception &exception) {
        std::lock_guard lock(completion_mutex_);
        asynchronous_error_ = exception.what();
      }
    });
  }

  void index_all() {
    const auto generation = pool_.generation();
    status_ = "Indexing all WAD metadata...";
    pool_.submit(
        2, generation, [this, generation, root = input_path_](std::stop_token) {
          GlobalCompletion completion;
          completion.generation = generation;
          try {
            completion.catalog =
                std::make_shared<gowtex::Catalog>(gowtex::scan_catalog(root));
          } catch (const std::exception &exception) {
            completion.error = exception.what();
          }
          std::lock_guard lock(completion_mutex_);
          global_completion_ = std::move(completion);
        });
  }

  void consume_completions() {
    std::lock_guard lock(completion_mutex_);
    if (enumerate_completion_ &&
        enumerate_completion_->generation == pool_.generation()) {
      if (!enumerate_completion_->error.empty()) {
        status_ = enumerate_completion_->error;
      } else {
        input_path_ = enumerate_completion_->root;
        wads_ = std::move(enumerate_completion_->wads);
        supplemental_ = std::move(enumerate_completion_->supplemental);
        status_ = std::to_string(wads_.size()) +
                  " WADs found. Select one to analyze.";
      }
      enumerate_completion_.reset();
      // Dead Nation folders hold only a couple of archives: open the largest.
      if (!wads_.empty() &&
          wads_.front().origin == gowtex::kResourceArchiveOrigin) {
        const auto largest = std::ranges::max_element(
            wads_, {}, &gowtex::WadDescriptor::file_size);
        select_wad(static_cast<int>(largest - wads_.begin()));
      }
    }
    if (wad_completion_ && wad_completion_->generation == pool_.generation()) {
      session_ = std::move(wad_completion_);
      thumbs_.assign(session_->scan.textures.size(), {});
      selected_texture_ = session_->scan.textures.empty() ? -1 : 0;
      schedule_background_after_frame_ = true;
      status_ = std::to_string(session_->scan.textures.size()) +
                " textures indexed in " +
                path_utf8(session_->scan.wad.relative_path) + '.';
    }
    if (global_completion_ &&
        global_completion_->generation == pool_.generation()) {
      if (!global_completion_->error.empty()) {
        status_ = global_completion_->error;
      } else {
        global_catalog_ = std::move(global_completion_->catalog);
        status_ = "Global metadata ready: " +
                  std::to_string(global_catalog_->textures.size()) +
                  " textures.";
      }
      global_completion_.reset();
    }
    while (!mip_completions_.empty()) {
      MipPayload payload = std::move(mip_completions_.front());
      mip_completions_.pop_front();
      if (!session_ || payload.generation != session_->generation)
        continue;
      if (payload.preview) {
        if (static_cast<int>(payload.texture_index) != selected_texture_ ||
            payload.face != preview_face_ || payload.mip != preview_mip_)
          continue;
        preview_queued_ = false;
        if (!payload.error.empty()) {
          preview_error_ = payload.error;
        } else {
          preview_image_ = create_gpu_image(payload);
          if (!preview_image_.view)
            preview_error_ = "D3D11 texture creation failed";
        }
      } else if (payload.texture_index < thumbs_.size()) {
        auto &state = thumbs_[payload.texture_index];
        if (!payload.error.empty()) {
          state.failed = true;
          state.error = payload.error;
        } else {
          state.image = create_gpu_image(payload);
          if (state.image.view) {
            vram_used_ += state.image.bytes;
          } else {
            state.failed = true;
            state.error = "D3D11 texture creation failed";
          }
        }
      }
    }
    if (!asynchronous_error_.empty()) {
      status_ = asynchronous_error_;
      asynchronous_error_.clear();
    }
    evict_gpu_cache();
  }

  GpuImage create_gpu_image(const MipPayload &payload) {
    GpuImage result;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = payload.width;
    description.Height = payload.height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = payload.format;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_IMMUTABLE;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA source{};
    source.pSysMem = payload.data.data();
    source.SysMemPitch = payload.row_pitch;
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device_->CreateTexture2D(&description, &source, &texture)))
      return result;
    if (FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr,
                                                 &result.view)))
      return {};
    result.width = payload.width;
    result.height = payload.height;
    result.bytes = payload.data.size();
    result.last_used = frame_;
    return result;
  }

  void schedule_thumb(std::size_t index, int priority) {
    if (!session_ || index >= thumbs_.size() || thumbs_[index].queued ||
        thumbs_[index].image.view)
      return;
    thumbs_[index].queued = true;
    auto session = session_;
    const auto target =
        static_cast<std::uint32_t>(std::max(64.0f, thumbnail_size_));
    const auto mip =
        choose_thumbnail_mip(session->scan.textures[index], target);
    pool_.submit(priority, session->generation,
                 [this, session, index, mip](std::stop_token) {
                   auto payload = read_mip(*session, index, 0, mip, false);
                   if (session->generation != pool_.generation())
                     return;
                   std::lock_guard lock(completion_mutex_);
                   mip_completions_.push_back(std::move(payload));
                 });
  }

  void schedule_preview() {
    if (!session_ || selected_texture_ < 0 || preview_queued_)
      return;
    preview_queued_ = true;
    preview_image_ = {};
    preview_error_.clear();
    auto session = session_;
    const std::size_t index = static_cast<std::size_t>(selected_texture_);
    const auto face = preview_face_;
    const auto mip = preview_mip_;
    pool_.submit(0, session->generation,
                 [this, session, index, face, mip](std::stop_token) {
                   auto payload = read_mip(*session, index, face, mip, true);
                   if (session->generation != pool_.generation())
                     return;
                   std::lock_guard lock(completion_mutex_);
                   mip_completions_.push_front(std::move(payload));
                 });
  }

  void release_gpu_cache() {
    thumbs_.clear();
    preview_image_ = {};
    preview_queued_ = false;
    vram_used_ = 0;
  }

  void evict_gpu_cache() {
    while (vram_used_ > kVramBudget) {
      std::size_t candidate = thumbs_.size();
      std::uint64_t oldest = UINT64_MAX;
      for (std::size_t index = 0; index < thumbs_.size(); ++index) {
        if (static_cast<int>(index) == selected_texture_ ||
            !thumbs_[index].image.view)
          continue;
        if (thumbs_[index].image.last_used < oldest) {
          oldest = thumbs_[index].image.last_used;
          candidate = index;
        }
      }
      if (candidate == thumbs_.size())
        break;
      vram_used_ -= thumbs_[candidate].image.bytes;
      thumbs_[candidate].image = {};
      thumbs_[candidate].queued = false;
    }
  }

  std::optional<std::filesystem::path> choose_folder() {
    ComPtr<IFileDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
      return std::nullopt;
    DWORD options{};
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    if (FAILED(dialog->Show(nullptr)))
      return std::nullopt;
    ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(&item)))
      return std::nullopt;
    PWSTR path{};
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
      return std::nullopt;
    std::filesystem::path result(path);
    CoTaskMemFree(path);
    return result;
  }

  bool is_texture_selected(const gowtex::TextureOccurrence &texture) const {
    return selected_texture_ids_.contains(texture.id);
  }

  void add_selected_texture(const gowtex::TextureOccurrence &texture) {
    if (!selected_texture_ids_.insert(texture.id).second)
      return;
    selected_textures_.push_back(texture);
  }

  void remove_selected_texture(const std::string &id) {
    if (!selected_texture_ids_.erase(id))
      return;
    std::erase_if(selected_textures_,
                  [&](const gowtex::TextureOccurrence &texture) {
                    return texture.id == id;
                  });
  }

  void set_texture_selected(const gowtex::TextureOccurrence &texture,
                            bool selected) {
    if (selected) {
      add_selected_texture(texture);
    } else {
      remove_selected_texture(texture.id);
    }
  }

  void export_selected_metadata_tsv() {
    if (selected_textures_.empty()) {
      status_ = "No selected textures to export.";
      return;
    }

    const auto output_path =
        executable_directory() / L"selected_texture_metadata.tsv";
    std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
    if (!output) {
      status_ = "Could not create " + path_utf8(output_path) + ".";
      return;
    }

    output << gowtex::texture_tsv_header() << '\n';
    for (const auto &texture : selected_textures_) {
      output << gowtex::texture_to_tsv(texture) << '\n';
    }
    output.close();
    if (!output) {
      status_ = "Could not finish writing " + path_utf8(output_path) + ".";
      return;
    }
    status_ = "Exported " + std::to_string(selected_textures_.size()) +
              " selected textures to " + path_utf8(output_path) + ".";
  }

  void render_toolbar() {
    if (ImGui::Button("Open folder...")) {
      if (const auto selected = choose_folder())
        start_enumeration(*selected);
    }
    ImGui::SameLine();
    if (ImGui::Button("Index All Metadata") && !wads_.empty())
      index_all();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220);
    ImGui::InputTextWithHint("##globalSearch", "Global texture search",
                             global_search_, sizeof(global_search_));
    ImGui::SameLine();
    if (selected_textures_.empty())
      ImGui::BeginDisabled();
    if (ImGui::Button("Export selected TSV"))
      export_selected_metadata_tsv();
    if (selected_textures_.empty())
      ImGui::EndDisabled();
    ImGui::SameLine();
    if (selected_textures_.empty())
      ImGui::BeginDisabled();
    if (ImGui::Button("Clear selected")) {
      selected_textures_.clear();
      selected_texture_ids_.clear();
      status_ = "Texture selection cleared.";
    }
    if (selected_textures_.empty())
      ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Text("Selected: %zu", selected_textures_.size());
    ImGui::SameLine();
    ImGui::TextUnformatted(status_.c_str());
  }

  void render_wad_list() {
    ImGui::Text("Input: %s", path_utf8(input_path_).c_str());
    ImGui::Separator();
    const std::string query = lower(global_search_);
    std::unordered_set<std::string> matching_wads;
    if (!query.empty() && global_catalog_) {
      for (const auto &texture : global_catalog_->textures) {
        if (lower(texture.name).find(query) != std::string::npos) {
          matching_wads.insert(lower(path_utf8(texture.wad_relative_path)));
        }
      }
    }
    for (std::size_t index = 0; index < wads_.size(); ++index) {
      bool visible = query.empty() || !global_catalog_;
      if (!visible && global_catalog_) {
        const std::string wad_key =
            lower(path_utf8(wads_[index].relative_path));
        visible = matching_wads.contains(wad_key);
      }
      if (!visible)
        continue;
      const std::string label =
          path_utf8(wads_[index].relative_path) + "##" + std::to_string(index);
      if (ImGui::Selectable(label.c_str(),
                            selected_wad_ == static_cast<int>(index))) {
        select_wad(static_cast<int>(index));
      }
      if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "%s\n%s\n%llu bytes", path_utf8(wads_[index].relative_path).c_str(),
            wads_[index].origin.c_str(),
            static_cast<unsigned long long>(wads_[index].file_size));
      }
    }
  }

  bool texture_passes_filter(const gowtex::TextureOccurrence &texture) const {
    const std::string query = lower(texture_filter_);
    return query.empty() ||
           lower(texture.name).find(query) != std::string::npos ||
           lower(texture.format_name).find(query) != std::string::npos;
  }

  void render_gallery() {
    if (!session_) {
      ImGui::TextWrapped(
          "Select a WAD. Only that WAD will be mapped and analyzed.");
      return;
    }
    ImGui::SetNextItemWidth(260);
    ImGui::InputTextWithHint("##filter", "Filter selected WAD", texture_filter_,
                             sizeof(texture_filter_));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(180);
    ImGui::SliderFloat("Thumbnail size", &thumbnail_size_, 128.0f, 320.0f,
                       "%.0f px");
    ImGui::SameLine();
    ImGui::Text("VRAM cache %.1f MiB",
                static_cast<double>(vram_used_) / (1024.0 * 1024.0));
    ImGui::Separator();

    filtered_indices_.clear();
    for (std::size_t index = 0; index < session_->scan.textures.size();
         ++index) {
      if (texture_passes_filter(session_->scan.textures[index]))
        filtered_indices_.push_back(index);
    }
    const float card_width = thumbnail_size_ + 18.0f;
    const int columns = std::max(
        1, static_cast<int>(ImGui::GetContentRegionAvail().x / card_width));
    const float card_height = thumbnail_size_ + 68.0f;
    const int rows =
        static_cast<int>((filtered_indices_.size() + columns - 1) / columns);
    ImGuiListClipper clipper;
    clipper.Begin(rows, card_height);
    while (clipper.Step()) {
      const int near_start = std::max(0, clipper.DisplayStart - 1) * columns;
      const int near_end = std::min(rows, clipper.DisplayEnd + 1) * columns;
      for (int position = near_start;
           position < near_end &&
           position < static_cast<int>(filtered_indices_.size());
           ++position) {
        const bool on_screen = position >= clipper.DisplayStart * columns &&
                               position < clipper.DisplayEnd * columns;
        schedule_thumb(filtered_indices_[position], on_screen ? 1 : 2);
      }
      for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
        for (int column = 0; column < columns; ++column) {
          const int position = row * columns + column;
          if (position >= static_cast<int>(filtered_indices_.size()))
            break;
          if (column)
            ImGui::SameLine();
          render_card(filtered_indices_[position], card_width, thumbnail_size_);
        }
      }
    }
    if (schedule_background_after_frame_) {
      for (std::size_t index = 0; index < session_->scan.textures.size();
           ++index) {
        schedule_thumb(index, 3);
      }
      schedule_background_after_frame_ = false;
    }
  }

  void render_card(std::size_t index, float width, float image_size) {
    const auto &texture = session_->scan.textures[index];
    auto &thumb = thumbs_[index];
    const bool selected_for_export = is_texture_selected(texture);
    ImGui::PushID(static_cast<int>(index));
    ImGui::BeginGroup();
    const ImVec2 position = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("card", ImVec2(width - 8.0f, image_size + 58.0f));
    const bool clicked = ImGui::IsItemClicked();
    const bool right_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);
    ImDrawList *draw = ImGui::GetWindowDrawList();
    const ImU32 border = selected_texture_ == static_cast<int>(index)
                             ? IM_COL32(80, 160, 255, 255)
                             : selected_for_export
                             ? IM_COL32(80, 210, 140, 255)
                             : IM_COL32(75, 75, 80, 255);
    draw->AddRectFilled(position,
                        offset(position, width - 8.0f, image_size + 58.0f),
                        IM_COL32(32, 34, 38, 255), 5.0f);
    draw->AddRect(position, offset(position, width - 8.0f, image_size + 58.0f),
                  border, 5.0f, 0, 2.0f);
    const ImVec2 image_min = offset(position, 5, 5);
    const ImVec2 image_max =
        offset(image_min, image_size - 10, image_size - 10);
    draw->AddRectFilled(image_min, image_max, IM_COL32(20, 20, 22, 255));
    if (thumb.image.view) {
      thumb.image.last_used = frame_;
      draw->AddImage(reinterpret_cast<ImTextureID>(thumb.image.view.Get()),
                     image_min, image_max);
    } else {
      const char *state = thumb.failed ? "Unsupported" : "Loading...";
      draw->AddText(offset(image_min, 8, 8), IM_COL32(180, 180, 180, 255),
                    state);
    }
    if (selected_for_export) {
      const ImVec2 badge_min = offset(position, width - 52.0f, 8.0f);
      const ImVec2 badge_max = offset(position, width - 14.0f, 28.0f);
      draw->AddRectFilled(badge_min, badge_max, IM_COL32(40, 135, 85, 240),
                          4.0f);
      draw->AddText(offset(badge_min, 7.0f, 3.0f), IM_COL32_WHITE, "TSV");
    }
    const std::string short_name = texture.name.size() > 29
                                       ? texture.name.substr(0, 27) + "..."
                                       : texture.name;
    draw->AddText(offset(position, 6, image_size - 1), IM_COL32_WHITE,
                  short_name.c_str());
    const std::string detail = texture.format_name + "  " +
                               std::to_string(texture.dds.width) + "x" +
                               std::to_string(texture.dds.height) + "  mips " +
                               std::to_string(texture.effective_mip_count);
    draw->AddText(offset(position, 6, image_size + 18),
                  IM_COL32(170, 175, 185, 255), detail.c_str());
    const std::string source = "chunk " + std::to_string(texture.chunk_index) +
                               (texture.face_count == 6 ? "  cubemap" : "");
    draw->AddText(offset(position, 6, image_size + 36),
                  IM_COL32(140, 145, 155, 255), source.c_str());
    if (clicked) {
      selected_texture_ = static_cast<int>(index);
      preview_face_ = 0;
      preview_mip_ = 0;
      preview_queued_ = false;
      preview_image_ = {};
    }
    if (right_clicked) {
      set_texture_selected(texture, !selected_for_export);
    }
    ImGui::EndGroup();
    ImGui::PopID();
  }

  void render_inspector() {
    if (!session_ || selected_texture_ < 0 ||
        selected_texture_ >= static_cast<int>(session_->scan.textures.size())) {
      ImGui::TextUnformatted("Select a texture.");
      render_selected_texture_list();
      return;
    }
    auto &texture =
        session_->scan.textures[static_cast<std::size_t>(selected_texture_)];
    bool changed = false;
    if (texture.face_count > 1) {
      int face = static_cast<int>(preview_face_);
      changed |= ImGui::SliderInt("Face", &face, 0,
                                  static_cast<int>(texture.face_count - 1));
      preview_face_ = static_cast<std::uint32_t>(face);
    }
    if (texture.effective_mip_count > 1) {
      int mip = static_cast<int>(preview_mip_);
      changed |= ImGui::SliderInt(
          "Mip", &mip, 0, static_cast<int>(texture.effective_mip_count - 1));
      preview_mip_ = static_cast<std::uint32_t>(mip);
    }
    if (changed) {
      preview_queued_ = false;
      preview_image_ = {};
    }
    schedule_preview();
    const float available = ImGui::GetContentRegionAvail().x;
    if (preview_image_.view) {
      const float aspect = static_cast<float>(preview_image_.height) /
                           static_cast<float>(preview_image_.width);
      const float height = std::min(available * aspect, 360.0f);
      ImGui::Image(reinterpret_cast<ImTextureID>(preview_image_.view.Get()),
                   ImVec2(available, height));
    } else {
      ImGui::Dummy(ImVec2(available, 180));
      if (!preview_error_.empty())
        ImGui::TextWrapped("%s", preview_error_.c_str());
      else
        ImGui::TextUnformatted("Loading preview...");
    }
    if (ImGui::Button("Dump selected...")) {
      if (const auto output = choose_folder()) {
        auto session = session_;
        const auto index = static_cast<std::size_t>(selected_texture_);
        gowtex::DumpOptions options;
        options.output_directory = *output;
        const auto generation = session->generation;
        status_ = "Dumping selected texture...";
        pool_.submit(
            0, generation, [this, session, index, options](std::stop_token) {
              const std::vector<const gowtex::TextureOccurrence *> textures{
                  &session->scan.textures[index]};
              const auto result = gowtex::dump_textures(textures, options);
              std::lock_guard lock(completion_mutex_);
              asynchronous_error_ =
                  result.errors.empty()
                      ? "Dump completed: " +
                            std::to_string(result.files_written) + " files."
                      : result.errors.front();
        });
      }
    }
    bool selected_for_export = is_texture_selected(texture);
    if (ImGui::Checkbox("Selected for TSV export", &selected_for_export)) {
      set_texture_selected(texture, selected_for_export);
    }
    render_selected_texture_list();
    ImGui::Separator();
    ImGui::TextWrapped("%s", texture.name.c_str());
    ImGui::Text("ID: %s", texture.id.c_str());
    ImGui::Text("WAD: %s", path_utf8(texture.wad_relative_path).c_str());
    ImGui::Text("Origin: %s", texture.origin.c_str());
    ImGui::Text("Chunk: %llu  type %u/%u",
                static_cast<unsigned long long>(texture.chunk_index),
                texture.chunk_type, texture.chunk_subtype);
    ImGui::Text("Chunk offset: 0x%llX",
                static_cast<unsigned long long>(texture.chunk_offset));
    ImGui::Text("%s offset: 0x%llX", texture.gnf.present ? "Payload" : "DDS",
                static_cast<unsigned long long>(texture.dds_offset));
    ImGui::Text("%s bytes: %llu", texture.gnf.present ? "Compressed" : "DDS",
                static_cast<unsigned long long>(texture.dds_size));
    ImGui::Text("Format: %s", texture.format_name.c_str());
    ImGui::Text("Dimensions: %u x %u", texture.dds.width, texture.dds.height);
    ImGui::Text("Mips: %u (raw %u)", texture.effective_mip_count,
                texture.dds.mipmap_count);
    ImGui::Text("Faces: %u", texture.face_count);
    if (texture.gnf.present) {
      const auto &gnf = texture.gnf;
      ImGui::Text("Raw bytes: %u  data offset %u", gnf.raw_size,
                  gnf.data_offset);
      ImGui::Text("GCN format %u/%u  tile mode %u  type %u", gnf.data_format,
                  gnf.num_format, gnf.tile_mode, gnf.type);
      ImGui::Text("Pitch: %u  pow2 pad %d", gnf.pitch, gnf.pow2_pad ? 1 : 0);
      ImGui::TextWrapped("T#: %08X %08X %08X %08X %08X %08X %08X %08X",
                         gnf.tsharp[0], gnf.tsharp[1], gnf.tsharp[2],
                         gnf.tsharp[3], gnf.tsharp[4], gnf.tsharp[5],
                         gnf.tsharp[6], gnf.tsharp[7]);
      ImGui::TextColored(texture.valid ? ImVec4(0.4f, 1, 0.4f, 1)
                                       : ImVec4(1, 0.4f, 0.4f, 1),
                         "Validation: %s", texture.validation_message.c_str());
      return;
    }
    ImGui::Text("DDS flags: 0x%08X", texture.dds.flags);
    ImGui::Text("PF flags: 0x%08X", texture.dds.pixel_format_flags);
    ImGui::Text("FourCC: 0x%08X", texture.dds.fourcc);
    ImGui::Text("Masks: %08X %08X %08X %08X", texture.dds.r_mask,
                texture.dds.g_mask, texture.dds.b_mask, texture.dds.a_mask);
    ImGui::Text("Caps: %08X %08X %08X %08X", texture.dds.caps,
                texture.dds.caps2, texture.dds.caps3, texture.dds.caps4);
    ImGui::Text("Wrapper: kind %u flags %u", texture.wrapper.kind,
                texture.wrapper.flags);
    ImGui::Text("Wrapper unknown: %016llX %016llX",
                static_cast<unsigned long long>(texture.wrapper.unknown1),
                static_cast<unsigned long long>(texture.wrapper.unknown2));
    ImGui::Text("Duplicates: %zu", texture.duplicate_count);
    ImGui::TextColored(texture.valid ? ImVec4(0.4f, 1, 0.4f, 1)
                                     : ImVec4(1, 0.4f, 0.4f, 1),
                       "Validation: %s", texture.validation_message.c_str());
    if (texture.has_supplemental) {
      ImGui::SeparatorText("Supplemental CSV");
      ImGui::Text("Source: %s", texture.supplemental.source_csv.c_str());
      ImGui::TextWrapped("Comment: %s", texture.supplemental.comment.c_str());
      ImGui::Text("Texture hash: %s",
                  texture.supplemental.texture_hash.c_str());
    }
    if (ImGui::CollapsingHeader("Raw headers")) {
      const auto wrapper_hex = gowtex::bytes_to_hex(texture.wrapper.raw);
      const auto dds_hex = gowtex::bytes_to_hex(texture.dds.raw);
      ImGui::TextWrapped("Wrapper: %s", wrapper_hex.c_str());
      ImGui::TextWrapped("DDS: %s", dds_hex.c_str());
    }
  }

  void render_selected_texture_list() {
    ImGui::SeparatorText("Selected TSV Textures");
    ImGui::Text("%zu selected", selected_textures_.size());
    if (selected_textures_.empty())
      return;

    if (ImGui::Button("Export TSV beside executable"))
      export_selected_metadata_tsv();
    ImGui::SameLine();
    if (ImGui::Button("Clear")) {
      selected_textures_.clear();
      selected_texture_ids_.clear();
      status_ = "Texture selection cleared.";
    }

    ImGui::BeginChild("SelectedTextures", ImVec2(0, 180),
                      ImGuiChildFlags_Borders);
    for (std::size_t index = 0; index < selected_textures_.size();) {
      const auto &selected = selected_textures_[index];
      ImGui::PushID(selected.id.c_str());
      if (ImGui::SmallButton("Remove")) {
        const std::string id = selected.id;
        ImGui::PopID();
        remove_selected_texture(id);
        continue;
      }
      ImGui::SameLine();
      ImGui::TextWrapped("%s | %s", selected.name.c_str(),
                         path_utf8(selected.wad_relative_path).c_str());
      if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s\nchunk %llu\n%s", selected.id.c_str(),
                          static_cast<unsigned long long>(
                              selected.chunk_index),
                          selected.format_name.c_str());
      }
      ImGui::PopID();
      ++index;
    }
    ImGui::EndChild();
  }

  ID3D11Device *device_{};
  PriorityPool pool_;
  std::filesystem::path input_path_;
  std::vector<gowtex::WadDescriptor> wads_;
  gowtex::SupplementalMetadataMap supplemental_;
  int selected_wad_{-1};
  int selected_texture_{-1};
  std::shared_ptr<WadSession> session_;
  std::shared_ptr<gowtex::Catalog> global_catalog_;
  std::vector<ThumbState> thumbs_;
  std::vector<std::size_t> filtered_indices_;
  std::vector<gowtex::TextureOccurrence> selected_textures_;
  std::unordered_set<std::string> selected_texture_ids_;
  GpuImage preview_image_;
  bool preview_queued_{};
  std::string preview_error_;
  std::uint32_t preview_face_{};
  std::uint32_t preview_mip_{};
  std::size_t vram_used_{};
  std::uint64_t frame_{};
  float thumbnail_size_{196.0f};
  bool schedule_background_after_frame_{};
  char texture_filter_[256]{};
  char global_search_[256]{};
  std::string status_;

  std::mutex completion_mutex_;
  std::optional<EnumerateCompletion> enumerate_completion_;
  std::shared_ptr<WadSession> wad_completion_;
  std::optional<GlobalCompletion> global_completion_;
  std::deque<MipPayload> mip_completions_;
  std::string asynchronous_error_;
};

struct D3DState {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain> swap_chain;
  ComPtr<ID3D11RenderTargetView> render_target;
  UINT pending_width{};
  UINT pending_height{};
};

D3DState *g_d3d{};

void create_render_target(D3DState &state) {
  ComPtr<ID3D11Texture2D> back_buffer;
  if (SUCCEEDED(state.swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) {
    state.device->CreateRenderTargetView(back_buffer.Get(), nullptr,
                                         &state.render_target);
  }
}

bool create_device(HWND window, D3DState &state) {
  DXGI_SWAP_CHAIN_DESC description{};
  description.BufferCount = 2;
  description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  description.OutputWindow = window;
  description.SampleDesc.Count = 1;
  description.Windowed = TRUE;
  description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  UINT flags = 0;
#ifdef _DEBUG
  flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
  D3D_FEATURE_LEVEL level{};
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0,
                                      D3D_FEATURE_LEVEL_10_0};
  HRESULT result = D3D11CreateDeviceAndSwapChain(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
      ARRAYSIZE(levels), D3D11_SDK_VERSION, &description, &state.swap_chain,
      &state.device, &level, &state.context);
  if (FAILED(result)) {
    result = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, ARRAYSIZE(levels),
        D3D11_SDK_VERSION, &description, &state.swap_chain, &state.device,
        &level, &state.context);
  }
  if (FAILED(result))
    return false;
  create_render_target(state);
  return true;
}

LRESULT WINAPI window_proc(HWND window, UINT message, WPARAM wparam,
                           LPARAM lparam) {
  if (ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam))
    return true;
  switch (message) {
  case WM_SIZE:
    if (g_d3d && wparam != SIZE_MINIMIZED) {
      g_d3d->pending_width = LOWORD(lparam);
      g_d3d->pending_height = HIWORD(lparam);
    }
    return 0;
  case WM_SYSCOMMAND:
    if ((wparam & 0xfff0) == SC_KEYMENU)
      return 0;
    break;
  case WM_DESTROY:
    PostQuitMessage(0);
    return 0;
  default:
    break;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  WNDCLASSEXW window_class{sizeof(window_class),
                           CS_CLASSDC,
                           window_proc,
                           0,
                           0,
                           instance,
                           nullptr,
                           nullptr,
                           nullptr,
                           nullptr,
                           L"GowTextureViewerWindow",
                           nullptr};
  RegisterClassExW(&window_class);
  HWND window = CreateWindowW(window_class.lpszClassName, L"GOW Texture Viewer",
                              WS_OVERLAPPEDWINDOW, 100, 100, 1600, 950, nullptr,
                              nullptr, instance, nullptr);
  D3DState d3d;
  g_d3d = &d3d;
  if (!create_device(window, d3d)) {
    UnregisterClassW(window_class.lpszClassName, instance);
    CoUninitialize();
    return 1;
  }
  ShowWindow(window, SW_SHOWDEFAULT);
  UpdateWindow(window);

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO &io = ImGui::GetIO();
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  ImGui::StyleColorsDark();
  ImGui_ImplWin32_Init(window);
  ImGui_ImplDX11_Init(d3d.device.Get(), d3d.context.Get());

  {
    Application application(d3d.device.Get());
    bool done = false;
    while (!done) {
      MSG message;
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
        if (message.message == WM_QUIT)
          done = true;
      }
      if (done)
        break;
      if (d3d.pending_width && d3d.pending_height) {
        d3d.render_target.Reset();
        d3d.swap_chain->ResizeBuffers(0, d3d.pending_width, d3d.pending_height,
                                      DXGI_FORMAT_UNKNOWN, 0);
        d3d.pending_width = d3d.pending_height = 0;
        create_render_target(d3d);
      }
      ImGui_ImplDX11_NewFrame();
      ImGui_ImplWin32_NewFrame();
      ImGui::NewFrame();
      application.render();
      ImGui::Render();
      constexpr float clear[] = {0.055f, 0.06f, 0.07f, 1.0f};
      d3d.context->OMSetRenderTargets(1, d3d.render_target.GetAddressOf(),
                                      nullptr);
      d3d.context->ClearRenderTargetView(d3d.render_target.Get(), clear);
      ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
      d3d.swap_chain->Present(1, 0);
    }
  }

  ImGui_ImplDX11_Shutdown();
  ImGui_ImplWin32_Shutdown();
  ImGui::DestroyContext();
  d3d.render_target.Reset();
  d3d.swap_chain.Reset();
  d3d.context.Reset();
  d3d.device.Reset();
  DestroyWindow(window);
  UnregisterClassW(window_class.lpszClassName, instance);
  CoUninitialize();
  return 0;
}
