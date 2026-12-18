#pragma once

#include <cstddef>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tp::domain::test {

struct TsvRow {
  int line = 0;
  std::vector<std::string> fields;
};

inline std::vector<std::string> split_tabs(std::string_view row) {
  std::vector<std::string> fields;
  std::size_t start = 0;
  while (true) {
    const std::size_t tab = row.find('\t', start);
    fields.emplace_back(row.substr(start, tab - start));
    if (tab == std::string_view::npos) {
      return fields;
    }
    start = tab + 1;
  }
}

// Reads a shared tests/vectors/*.tsv file, skipping blank, comment and header lines.
// Rows with the wrong column count are reported as test failures and dropped.
inline std::vector<TsvRow> load_tsv(const char *path, std::size_t columns,
                                    std::string_view header_prefix) {
  std::ifstream in(path);
  EXPECT_TRUE(in.is_open()) << "cannot open " << path;
  std::vector<TsvRow> rows;
  std::string row;
  int line = 0;
  while (std::getline(in, row)) {
    ++line;
    if (row.empty() || row.front() == '#' || row.starts_with(header_prefix)) {
      continue;
    }
    auto fields = split_tabs(row);
    if (fields.size() != columns) {
      ADD_FAILURE() << path << " line " << line << ": expected " << columns << " columns, got "
                    << fields.size();
      continue;
    }
    rows.push_back(TsvRow{.line = line, .fields = std::move(fields)});
  }
  return rows;
}

} // namespace tp::domain::test
