#pragma once

#include "core/catalog.h"

#include <string>

namespace gowtex {

[[nodiscard]] std::string texture_to_json(const TextureOccurrence &texture,
                                          bool include_schema = false);
[[nodiscard]] std::string texture_csv_header();
[[nodiscard]] std::string texture_to_csv(const TextureOccurrence &texture);
[[nodiscard]] std::string texture_tsv_header();
[[nodiscard]] std::string texture_to_tsv(const TextureOccurrence &texture);
[[nodiscard]] std::string texture_table_header();
[[nodiscard]] std::string texture_to_table(const TextureOccurrence &texture);

} // namespace gowtex
