#include "core/catalog.h"
#include "core/dump.h"
#include "core/metadata_output.h"

#include <Windows.h>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using gowtex::TextureOccurrence;

struct Arguments {
  std::string command;
  std::filesystem::path input = gowtex::kDefaultInputPath;
  std::filesystem::path output;
  std::string output_format = "jsonl";
  std::string wad;
  std::vector<std::string> ids;
  std::vector<std::string> names;
  std::vector<std::string> regexes;
  std::vector<std::string> only;
  bool all{};
  bool overwrite{};
  bool help{};
};

std::string utf8(const std::wstring &value) {
  if (value.empty())
    return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()), nullptr,
                                       0, nullptr, nullptr);
  std::string result(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                      result.data(), size, nullptr, nullptr);
  return result;
}

std::string path_utf8(const std::filesystem::path &path) {
  const auto value = path.generic_u8string();
  return {reinterpret_cast<const char *>(value.data()), value.size()};
}

void print_root_help() {
  std::cout << R"(GOW Texture Viewer CLI

Usage:
  gowtex <command> [options]

Commands:
  list    Immediately scan every WAD recursively and list all texture metadata.
  scan    Print aggregate WAD/chunk/texture statistics.
  info    Print complete JSON metadata for matching textures.
  dump    Dump textures from exactly one explicitly selected WAD.

Global options:
  --input <directory>    Input root. Defaults to the configured PS4_LE directory.
  -h, --help, -help      Show help.

List examples:
  gowtex list
  gowtex list --format csv > textures.csv
  gowtex list --format table --wad BAS100.WAD

Dump rule:
  Every dump requires --wad. Cross-WAD dumping is intentionally unsupported.

Dump examples:
  gowtex dump --wad BAS100.WAD --name TX9ACE0393.589638EE.dds --output dump
  gowtex dump --wad BAS100.WAD --regex "^TX.*" --output dump --only dds,json
  gowtex dump --wad ORIGINAL/COSTUMEIMAGES.WAD --all --output dump

Run 'gowtex <command> --help' for command-specific options.
)";
}

void print_list_help() {
  std::cout << R"(Usage:
  gowtex list [--input <directory>] [--format jsonl|csv|table]
              [--wad <relative-wad>] [--name <name>] [--regex <expression>]

Without filters, list scans every WAD recursively and emits complete metadata for
every texture. JSONL is the default and contains all known/raw metadata fields.
CSV is complete and flattened. Table is compact and intended for terminals.
)";
}

void print_dump_help() {
  std::cout << R"(Usage:
  gowtex dump --wad <relative-wad>
              (--all | --id <chunk-index-or-id> | --name <name> | --regex <expression>)
              --output <directory> [--only dds,png,json] [--overwrite]

Required:
  --wad <relative-wad>   Select exactly one WAD. A filename/stem is accepted only
                         when it identifies one WAD unambiguously.
  --output <directory>   Dump destination.
  One selector           --all, --id, --name, or --regex.

Output defaults to DDS + mip-0 PNG + complete JSON metadata. Cubemaps produce
six PNG face files. Existing files are refused unless --overwrite is supplied.

Examples:
  gowtex dump --wad BAS100.WAD --id 1234 --output dump
  gowtex dump --wad BAS100.WAD --name texture.dds --output dump --only dds,json
  gowtex dump --wad BAS100.WAD --regex "^TX9" --output dump
  gowtex dump --wad ORIGINAL/COSTUMEIMAGES.WAD --all --output dump
)";
}

void print_scan_help() {
  std::cout << "Usage: gowtex scan [--input <directory>]\n";
}

void print_info_help() {
  std::cout << R"(Usage:
  gowtex info [--input <directory>] (--id <id> | --name <name> | --regex <expression>)

Scans all WADs and emits complete JSONL metadata for every match.
)";
}

std::wstring require_value(int &index, int argc, wchar_t **argv,
                           const wchar_t *option) {
  if (index + 1 >= argc) {
    throw std::runtime_error("missing value for " + utf8(option));
  }
  return argv[++index];
}

Arguments parse_arguments(int argc, wchar_t **argv) {
  Arguments arguments;
  if (argc < 2) {
    arguments.help = true;
    return arguments;
  }
  const std::wstring first = argv[1];
  if (first == L"-h" || first == L"--help" || first == L"-help") {
    arguments.help = true;
    return arguments;
  }
  arguments.command = utf8(first);
  for (int index = 2; index < argc; ++index) {
    const std::wstring option = argv[index];
    if (option == L"-h" || option == L"--help" || option == L"-help") {
      arguments.help = true;
    } else if (option == L"--input") {
      arguments.input = require_value(index, argc, argv, L"--input");
    } else if (option == L"--output") {
      arguments.output = require_value(index, argc, argv, L"--output");
    } else if (option == L"--format") {
      arguments.output_format =
          utf8(require_value(index, argc, argv, L"--format"));
    } else if (option == L"--wad") {
      arguments.wad = utf8(require_value(index, argc, argv, L"--wad"));
    } else if (option == L"--id") {
      arguments.ids.push_back(utf8(require_value(index, argc, argv, L"--id")));
    } else if (option == L"--name") {
      arguments.names.push_back(
          utf8(require_value(index, argc, argv, L"--name")));
    } else if (option == L"--regex") {
      arguments.regexes.push_back(
          utf8(require_value(index, argc, argv, L"--regex")));
    } else if (option == L"--only") {
      arguments.only.push_back(
          utf8(require_value(index, argc, argv, L"--only")));
    } else if (option == L"--all") {
      arguments.all = true;
    } else if (option == L"--overwrite") {
      arguments.overwrite = true;
    } else {
      throw std::runtime_error("unknown option: " + utf8(option));
    }
  }
  return arguments;
}

bool matches_text_filters(const TextureOccurrence &texture,
                          const Arguments &arguments) {
  if (!arguments.names.empty() &&
      std::none_of(arguments.names.begin(), arguments.names.end(),
                   [&](const std::string &value) {
                     return gowtex::normalized_key(value) ==
                            gowtex::normalized_key(texture.name);
                   })) {
    return false;
  }
  if (!arguments.ids.empty() &&
      std::none_of(arguments.ids.begin(), arguments.ids.end(),
                   [&](const std::string &value) {
                     return value == texture.id ||
                            value == std::to_string(texture.chunk_index);
                   })) {
    return false;
  }
  if (!arguments.regexes.empty()) {
    bool matched = false;
    for (const auto &expression : arguments.regexes) {
      if (std::regex_search(texture.name,
                            std::regex(expression, std::regex::icase))) {
        matched = true;
        break;
      }
    }
    if (!matched)
      return false;
  }
  return true;
}

const gowtex::WadDescriptor &
resolve_wad(const std::vector<gowtex::WadDescriptor> &wads,
            const std::string &requested) {
  const std::string key = gowtex::normalized_key(requested);
  std::vector<const gowtex::WadDescriptor *> exact_matches;
  for (const auto &wad : wads) {
    if (gowtex::normalized_key(path_utf8(wad.relative_path)) == key) {
      exact_matches.push_back(&wad);
    }
  }
  if (exact_matches.size() == 1) {
    return *exact_matches.front();
  }
  std::vector<const gowtex::WadDescriptor *> matches;
  for (const auto &wad : wads) {
    const std::string filename =
        gowtex::normalized_key(path_utf8(wad.relative_path.filename()));
    const std::string stem =
        gowtex::normalized_key(path_utf8(wad.relative_path.stem()));
    if (filename == key || stem == key) {
      matches.push_back(&wad);
    }
  }
  if (matches.empty()) {
    throw std::runtime_error("WAD not found: " + requested);
  }
  if (matches.size() != 1) {
    std::string message = "ambiguous WAD; use a relative path. Candidates:";
    for (const auto *wad : matches) {
      message += "\n  " + path_utf8(wad->relative_path);
    }
    throw std::runtime_error(message);
  }
  return *matches.front();
}

int run_list(const Arguments &arguments) {
  if (arguments.output_format != "jsonl" && arguments.output_format != "csv" &&
      arguments.output_format != "table") {
    throw std::runtime_error("--format must be jsonl, csv, or table");
  }
  const auto catalog = gowtex::scan_catalog(arguments.input);
  const gowtex::WadDescriptor *wad_filter =
      arguments.wad.empty() ? nullptr
                            : &resolve_wad(catalog.wads, arguments.wad);
  if (arguments.output_format == "csv") {
    std::cout << gowtex::texture_csv_header() << '\n';
  } else if (arguments.output_format == "table") {
    std::cout << gowtex::texture_table_header() << '\n';
  }
  for (const auto &texture : catalog.textures) {
    if (wad_filter &&
        gowtex::normalized_key(path_utf8(texture.wad_relative_path)) !=
            gowtex::normalized_key(path_utf8(wad_filter->relative_path)))
      continue;
    if (!matches_text_filters(texture, arguments))
      continue;
    if (arguments.output_format == "csv") {
      std::cout << gowtex::texture_to_csv(texture) << '\n';
    } else if (arguments.output_format == "table") {
      std::cout << gowtex::texture_to_table(texture) << '\n';
    } else {
      std::cout << gowtex::texture_to_json(texture) << '\n';
    }
  }
  for (const auto &error : catalog.errors) {
    std::cerr << "warning: " << error << '\n';
  }
  return catalog.errors.empty() ? 0 : 1;
}

int run_scan(const Arguments &arguments) {
  const auto catalog = gowtex::scan_catalog(arguments.input);
  std::set<std::string> unique_names;
  std::size_t cubemaps = 0;
  for (const auto &texture : catalog.textures) {
    unique_names.insert(gowtex::normalized_key(texture.name));
    if (texture.face_count == 6)
      ++cubemaps;
  }
  std::cout << "WADs: " << catalog.wads.size() << '\n'
            << "Chunks: " << catalog.chunk_count << '\n'
            << "Texture occurrences: " << catalog.textures.size() << '\n'
            << "Unique texture names: " << unique_names.size() << '\n'
            << "Cubemap occurrences: " << cubemaps << '\n'
            << "Errors: " << catalog.errors.size() << '\n';
  return catalog.errors.empty() ? 0 : 1;
}

int run_info(const Arguments &arguments) {
  if (arguments.ids.empty() && arguments.names.empty() &&
      arguments.regexes.empty()) {
    throw std::runtime_error("info requires --id, --name, or --regex");
  }
  const auto catalog = gowtex::scan_catalog(arguments.input);
  const gowtex::WadDescriptor *wad_filter =
      arguments.wad.empty() ? nullptr
                            : &resolve_wad(catalog.wads, arguments.wad);
  std::size_t matches = 0;
  for (const auto &texture : catalog.textures) {
    if (wad_filter &&
        gowtex::normalized_key(path_utf8(texture.wad_relative_path)) !=
            gowtex::normalized_key(path_utf8(wad_filter->relative_path)))
      continue;
    if (matches_text_filters(texture, arguments)) {
      std::cout << gowtex::texture_to_json(texture, true) << '\n';
      ++matches;
    }
  }
  if (matches == 0) {
    std::cerr << "no textures matched\n";
    return 1;
  }
  return 0;
}

int run_dump(const Arguments &arguments) {
  if (arguments.wad.empty()) {
    throw std::runtime_error(
        "dump requires --wad <relative-wad>; run 'gowtex dump --help'");
  }
  if (arguments.output.empty()) {
    throw std::runtime_error("dump requires --output <directory>");
  }
  if (!arguments.all && arguments.ids.empty() && arguments.names.empty() &&
      arguments.regexes.empty()) {
    throw std::runtime_error("dump requires --all, --id, --name, or --regex");
  }

  const auto wads = gowtex::enumerate_wads(arguments.input);
  const auto &wad = resolve_wad(wads, arguments.wad);
  const auto supplemental = gowtex::load_supplemental_metadata(arguments.input);
  const auto scanned = gowtex::scan_wad(wad, supplemental);
  if (!scanned.errors.empty()) {
    throw std::runtime_error("selected WAD failed validation: " +
                             scanned.errors.front());
  }

  std::vector<const TextureOccurrence *> selected;
  for (const auto &texture : scanned.textures) {
    if (arguments.all || matches_text_filters(texture, arguments)) {
      selected.push_back(&texture);
    }
  }

  gowtex::DumpOptions options;
  options.output_directory = arguments.output;
  options.overwrite = arguments.overwrite;
  if (!arguments.only.empty()) {
    options.write_dds = false;
    options.write_png = false;
    options.write_json = false;
    for (const auto &group : arguments.only) {
      std::size_t start = 0;
      while (start <= group.size()) {
        const auto comma = group.find(',', start);
        const std::string item =
            gowtex::normalized_key(group.substr(start, comma - start));
        if (item == "dds")
          options.write_dds = true;
        else if (item == "png")
          options.write_png = true;
        else if (item == "json")
          options.write_json = true;
        else
          throw std::runtime_error("--only accepts dds, png, and json");
        if (comma == std::string::npos)
          break;
        start = comma + 1;
      }
    }
  }

  const auto result = gowtex::dump_textures(selected, options);
  for (const auto &error : result.errors) {
    std::cerr << "error: " << error << '\n';
  }
  std::cout << "Dumped " << result.textures_processed << " texture(s), wrote "
            << result.files_written << " file(s).\n";
  return result.errors.empty() ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t **argv) {
  SetConsoleOutputCP(CP_UTF8);
  try {
    const Arguments arguments = parse_arguments(argc, argv);
    if (arguments.help || arguments.command.empty()) {
      if (arguments.command == "list")
        print_list_help();
      else if (arguments.command == "dump")
        print_dump_help();
      else if (arguments.command == "scan")
        print_scan_help();
      else if (arguments.command == "info")
        print_info_help();
      else
        print_root_help();
      return 0;
    }
    if (arguments.command == "list")
      return run_list(arguments);
    if (arguments.command == "scan")
      return run_scan(arguments);
    if (arguments.command == "info")
      return run_info(arguments);
    if (arguments.command == "dump")
      return run_dump(arguments);
    std::cerr << "error: unknown command: " << arguments.command << "\n\n";
    print_root_help();
    return 2;
  } catch (const std::regex_error &exception) {
    std::cerr << "error: invalid regular expression: " << exception.what()
              << '\n';
    return 2;
  } catch (const std::exception &exception) {
    std::cerr << "error: " << exception.what() << '\n';
    return 2;
  }
}
