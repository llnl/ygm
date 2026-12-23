// Copyright 2019-2025 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <array>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <ygm/comm.hpp>
#include <ygm/io/find_files.hpp>

#ifdef BUILD_ARROW
#include <arrow/io/interfaces.h>
#endif

#include <parquet/api/reader.h>
#include <parquet/metadata.h>
#include <parquet/types.h>

namespace ygm::io {

namespace detail {

// List of supported Parquet::Type types
// parquet::Type::FIXED_LEN_BYTE_ARRAY is not supported
constexpr std::array<parquet::Type::type, 6> supported_parquet_types = {
    parquet::Type::BOOLEAN, parquet::Type::INT32,  parquet::Type::INT64,
    parquet::Type::FLOAT,   parquet::Type::DOUBLE, parquet::Type::BYTE_ARRAY,
};

/// Check if the data type is supported by this parser.
inline constexpr bool is_supported_parquet_type(
    const parquet::Type::type type) {
  for (const auto &supported_type : supported_parquet_types) {
    if (type == supported_type) {
      return true;
    }
  }
  return false;
}

/// Holds parquet data type information.
/// Just a utility wrapper around parquet::Type::type.
struct parquet_data_type {
  parquet::Type::type type{parquet::Type::type::UNDEFINED};

  bool equal(const parquet::Type::type other_type) const {
    return other_type == type;
  }

  /// Check if the data type is supported by this parser.
  bool supported() const { return is_supported_parquet_type(type); }

  friend std::ostream &operator<<(std::ostream &, const parquet_data_type &);
};

inline std::ostream &operator<<(std::ostream &os, const parquet_data_type &t) {
  os << parquet::TypeToString(t.type);
  if (!t.supported()) {
    os << " (unsupported)";
  }
  return os;
}

}  // namespace detail

/// Distributed Parquet reader with whole-file assignments.
/// Nested or hierarchical columns are not supported.
class parquet_parser {
 public:
  // List of C++ types supported by this parser
  // Note: there is no uint types in Parquet
  using parquet_type_variant =
      std::variant<std::monostate, bool, int32_t, int64_t, float, double,
                   std::string>;

  struct column_schema_type {
    detail::parquet_data_type type;
    std::string               name;
    // If true, this parser can not handle this column data.
    // This can happen due to unsupported data type or non-flat column
    // structure.
    bool unsupported{false};

    template <typename Archive>
    void serialize(Archive &archive) {
      archive(type.type, name, unsupported);
    }
  };

  /// Collectively discover, assign, and inspect filesystem Parquet files.
  parquet_parser(ygm::comm &comm, const std::vector<std::string> &stringpaths,
                 const bool recursive = false)
      : m_comm(comm),
        m_file_list(comm, stringpaths, recursive, true, ".parquet",
                    is_file_good) {
    init();
  }

#ifdef BUILD_ARROW
  /// Collectively discover and assign filesystem files and S3 objects.
  /// Each rank supplies a non-null shared pointer to an initialized S3
  /// filesystem. The parser shares ownership of the filesystem.
  parquet_parser(ygm::comm &comm,
                 std::shared_ptr<arrow::fs::S3FileSystem> filesystem,
                 const std::vector<std::string> &paths_or_uris,
                 const bool                      recursive = false)
      : m_comm(comm),
        m_file_list(comm, std::move(filesystem), paths_or_uris, recursive, true,
                    ".parquet", is_file_good) {
    init();
  }
#endif  // BUILD_ARROW

  ~parquet_parser() { m_comm.barrier(); }

  /// @brief Returns a list of column schema (simpler version).
  /// The order of the schema is the same as the order of Parquet column
  /// indices (ascending order).
  /// This function assumes that all files have the same schema.
  /// Available on every rank; empty when there are no accepted inputs.
  const std::vector<column_schema_type> &get_schema() const {
    return m_col_schema;
  }

  /// @brief Return the representative Parquet file schema as a string.
  /// Available on every rank; empty when there are no accepted inputs.
  const std::string &schema_to_string() const { return m_schema_string; }

  /// @brief Read all rows and call the function for each row.
  /// @param fn  A function to call for every row.
  /// Expected signature is void(const std::vector<parquet_type_variant>&).
  /// The value of an unsupported column is set to std::monostate.
  /// @param num_rows Max number of rows the rank to read.
  template <typename Function>
    requires std::invocable<Function, const std::vector<parquet_type_variant> &>
  void for_all(Function     fn,
               const size_t num_rows = std::numeric_limits<size_t>::max()) {
    read_parquet_files(fn, num_rows);
  }

  /// @brief for_all(), read only the specified columns.
  template <typename Function>
    requires std::invocable<Function, const std::vector<parquet_type_variant> &>
  void for_all(const std::vector<std::string> &columns, Function fn,
               const size_t num_rows = std::numeric_limits<size_t>::max()) {
    read_parquet_files(fn, num_rows, columns);
  }

  /// @brief Return the first row assigned to the rank.
  /// Return nullopt if no row was assigned.
  std::optional<std::vector<parquet_type_variant>> peek() {
    std::optional<std::vector<parquet_type_variant>> row;
    read_parquet_files(
        [&row](const std::vector<parquet_type_variant> &r) { row = r; }, 1);
    return row;
  }

  /// @brief Return the total number of files
  size_t num_files() const { return m_num_files; }

  /// @brief Return the number of rows in all files
  size_t num_rows() const { return m_num_rows; }

 private:
  void init() {
    size_t local_rows = 0;
    bool   has_schema = false;
    for (const auto &path : m_file_list.local_files()) {
      if (inspect_input(path, has_schema, local_rows)) {
        m_local_files.push_back(path);
      }
    }
    size_t local_files = m_local_files.size();
#ifdef BUILD_ARROW
    for (const auto &object : m_file_list.local_s3_objects()) {
      // Keep the same hidden-file policy as for filesystem inputs.
      const std::string_view key(object.key);
      const auto             slash = key.rfind('/');
      const auto filename = key.substr(slash == key.npos ? 0 : slash + 1);
      if (!filename.starts_with('.') &&
          inspect_input(object, has_schema, local_rows)) {
        m_local_s3_objects.push_back(object);
      }
    }
    local_files += m_local_s3_objects.size();
#endif
    m_num_files = ::ygm::sum(local_files, m_comm);
    m_num_rows  = ::ygm::sum(local_rows, m_comm);

    // Choose the lowest rank with an accepted input. Idle ranks need the
    // representative schema too, and an empty dataset has no schema source.
    const int schema_rank =
        ::ygm::min(has_schema ? m_comm.rank() : m_comm.size(), m_comm);
    if (schema_rank != m_comm.size()) {
      auto parser = m_comm.make_ygm_ptr(*this);
      if (m_comm.rank() == schema_rank) {
        m_comm.async_bcast(
            [](ygm::ygm_ptr<parquet_parser>           dest,
               const std::vector<column_schema_type> &schema,
               const std::string                     &schema_string) {
              dest->m_col_schema    = schema;
              dest->m_schema_string = schema_string;
            },
            parser, m_col_schema, m_schema_string);
      }
      m_comm.barrier();
    }
  }

  static std::string input_name(const stdfs::path &path) {
    return path.string();
  }

  static std::unique_ptr<parquet::ParquetFileReader> open_file(
      const stdfs::path &path) {
    return parquet::ParquetFileReader::OpenFile(path.string());
  }

#ifdef BUILD_ARROW
  static std::string input_name(const s3_object_info &object) {
    return "s3://" + object.bucket + "/" + object.key;
  }

  std::unique_ptr<parquet::ParquetFileReader> open_file(
      const s3_object_info &object) const {
    auto file = m_file_list.s3_filesystem()->OpenInputFile(object.bucket + "/" +
                                                           object.key);
    if (!file.ok()) {
      throw std::runtime_error(file.status().ToString());
    }
    return parquet::ParquetFileReader::Open(std::move(*file));
  }
#endif

  // Called by file_list before partitioning filesystem inputs. Format
  // validation requires a readable Parquet footer, not just an extension.
  static bool is_file_good(const stdfs::path &path) {
    if (path.filename().string().starts_with('.')) {
      return false;
    }
    try {
      return open_file(path) != nullptr;
    } catch (const std::exception &e) {
      std::cerr << "WARNING: Cannot open Parquet file: " << path << ": "
                << e.what() << std::endl;
      return false;
    }
  }

  template <typename Input>
  bool inspect_input(const Input &input, bool &has_schema, size_t &local_rows) {
    try {
      auto       reader   = open_file(input);
      const auto metadata = reader->metadata();
      if (metadata->num_rows() < 0) {
        throw std::runtime_error("negative row count in Parquet metadata");
      }
      if (!has_schema) {
        m_col_schema    = read_file_schema(*metadata->schema());
        m_schema_string = metadata->schema()->ToString();
        has_schema      = true;
      }
      local_rows += static_cast<size_t>(metadata->num_rows());
      return true;
    } catch (const std::exception &e) {
      m_comm.cerr("WARNING: Skipping Parquet input ", input_name(input), ": ",
                  e.what());
      return false;
    }
  }

  static std::vector<column_schema_type> read_file_schema(
      const parquet::SchemaDescriptor &file_schema) {
    const size_t                    num_cols = file_schema.num_columns();
    std::vector<column_schema_type> schema;
    schema.reserve(num_cols);
    for (size_t i = 0; i < num_cols; ++i) {
      // Assumes that Parquet column index space is contiguous, i.e., [0,
      // num_cols).
      const auto *column = file_schema.Column(i);
      auto        ptype  = detail::parquet_data_type{column->physical_type()};
      // Check if the type is supported
      bool unsupported = !detail::is_supported_parquet_type(ptype.type);
      // Check if the column is flat
      if (column->max_definition_level() != 1 ||
          column->max_repetition_level() != 0) {
        // The column is not flat, which is not supported by this parser.
        unsupported = true;
        // Memo: for definition and repetition levels, see
        // https://blog.x.com/engineering/en_us/a/2013/dremel-made-simple-with-parquet
      }
      schema.push_back(
          {.type = ptype, .name = column->name(), .unsupported = unsupported});
    }
    return schema;
  }

  /// Read multiple parquet files in parallel (MPI)
  /// This function does not read a single file using multiple MPI ranks.
  template <typename Function>
    requires std::invocable<Function, const std::vector<parquet_type_variant> &>
  void read_parquet_files(
      Function fn, const size_t max_num_rows_to_read,
      std::optional<std::vector<std::string>> columns = std::nullopt) {
    size_t     count_rows    = 0;
    const auto read_assigned = [&](const auto &inputs) {
      for (const auto &input : inputs) {
        if (count_rows == max_num_rows_to_read) {
          break;
        }
        count_rows += read_parquet_file(
            input, fn, max_num_rows_to_read - count_rows, columns);
      }
    };
    read_assigned(m_local_files);
#ifdef BUILD_ARROW
    read_assigned(m_local_s3_objects);
#endif
  }

  /// Read a parquet file and call a function for each row.
  /// If 'columns' is not empty, only the specified columns are read.
  template <typename Input, typename Function>
    requires std::invocable<Function, const std::vector<parquet_type_variant> &>
  size_t read_parquet_file(
      const Input &input, Function &fn, const size_t max_num_rows_to_read,
      const std::optional<std::vector<std::string>> &columns_to_read) {
    const auto name = input_name(input);
    m_comm.log(log_level::info, "Beginning to read file " + name);
    size_t num_read_rows = 0;
    try {
      // Create a ParquetReader instance
      auto parquet_reader = open_file(input);

      // Get the File MetaData
      std::shared_ptr<parquet::FileMetaData> file_metadata =
          parquet_reader->metadata();

      // Get the number of Columns
      const size_t num_columns = file_metadata->num_columns();
      if (num_columns != m_col_schema.size()) {
        throw std::runtime_error("Incompatible Parquet column count");
      }

      // Find the column indices to read
      // Also, remove unsupported columns from the read list
      std::vector<size_t>     column_indices;
      static constexpr size_t k_invalid_col_index =
          std::numeric_limits<size_t>::max();
      if (columns_to_read) {
        for (const auto &col_name : *columns_to_read) {
          auto it = std::find_if(m_col_schema.begin(), m_col_schema.end(),
                                 [&col_name](const column_schema_type &col) {
                                   return col.name == col_name;
                                 });
          if (it != m_col_schema.end()) {
            const auto col_index = std::distance(m_col_schema.begin(), it);
            // Check if the column is supported
            column_indices.push_back(col_index);
          } else {
            column_indices.push_back(k_invalid_col_index);
          }
        }
      } else {
        // Read all columns. Fill the column indices with the range [0,
        // num_columns)
        column_indices.resize(num_columns);
        std::iota(column_indices.begin(), column_indices.end(), 0);
      }

      // Get the number of RowGroups
      const size_t num_row_groups = file_metadata->num_row_groups();

      // Iterate over all the RowGroups in the file
      for (size_t r = 0; r < num_row_groups; ++r) {
        std::shared_ptr<parquet::RowGroupReader> row_group_reader =
            parquet_reader->RowGroup(r);

        const auto num_rows = row_group_reader->metadata()->num_rows();

        // Vector of vectors to hold the read values
        // An inner vector holds the values of the same column
        std::vector<std::vector<parquet_type_variant>> read_buf(
            column_indices.size());

        // Read the columns in the RowGroup
        for (size_t ci = 0; ci < column_indices.size(); ++ci) {
          // Assign std::monostate if A) there is no column associated with the
          // name (invalid index), or B) the column is unsupported.
          if (column_indices[ci] == k_invalid_col_index ||
              m_col_schema[column_indices[ci]].unsupported) {
            read_buf[ci].resize(num_rows, std::monostate{});
            continue;
          }

          const auto &col_metadata = m_col_schema[column_indices[ci]];
          const auto *column =
              file_metadata->schema()->Column(column_indices[ci]);
          // Avoid dispatching to the wrong typed reader on a mismatched file.
          if (!col_metadata.type.equal(column->physical_type()) ||
              column->max_definition_level() != 1 ||
              column->max_repetition_level() != 0) {
            throw std::runtime_error("Incompatible Parquet column: " +
                                     col_metadata.name);
          }
          auto column_reader = row_group_reader->Column(column_indices[ci]);
          assert(!col_metadata.unsupported);

          // Read the all column data of the row group
          if (col_metadata.type.equal(parquet::Type::BOOLEAN)) {
            read_buf[ci] =
                typed_row_group_read<parquet::Type::BOOLEAN>(*column_reader);
          } else if (col_metadata.type.equal(parquet::Type::INT32)) {
            read_buf[ci] =
                typed_row_group_read<parquet::Type::INT32>(*column_reader);
          } else if (col_metadata.type.equal(parquet::Type::INT64)) {
            read_buf[ci] =
                typed_row_group_read<parquet::Type::INT64>(*column_reader);
          } else if (col_metadata.type.equal(parquet::Type::FLOAT)) {
            read_buf[ci] =
                typed_row_group_read<parquet::Type::FLOAT>(*column_reader);
          } else if (col_metadata.type.equal(parquet::Type::DOUBLE)) {
            read_buf[ci] =
                typed_row_group_read<parquet::Type::DOUBLE>(*column_reader);
          } else if (col_metadata.type.equal(parquet::Type::BYTE_ARRAY)) {
            read_buf[ci] =
                typed_row_group_read<parquet::Type::BYTE_ARRAY>(*column_reader);
          } else {
            std::cerr << "Unsupported column type: " << col_metadata.type
                      << std::endl;
            throw std::runtime_error("Unsupported Parquet column type");
          }

          // As this parser supports only flat columns,
          // the number of rows read must be equal to the number of rows in
          // the RowGroup.
          if (read_buf[ci].size() != size_t(num_rows)) {
            std::cerr << "Error reading column " << column_indices[ci] << ": "
                      << read_buf[ci].size() << " rows read, expected "
                      << num_rows << " rows." << std::endl;
            throw std::runtime_error("Error reading Parquet file");
          }
        }

        // Finally, call the user function for each row
        for (size_t i = 0; i < size_t(num_rows); ++i) {
          if (num_read_rows == max_num_rows_to_read) {
            return max_num_rows_to_read;  // Read enough rows
          }
          assert(num_read_rows < max_num_rows_to_read);

          std::vector<parquet_type_variant> row;
          for (size_t j = 0; j < column_indices.size(); ++j) {
            row.push_back(std::move(read_buf[j][i]));
          }
          fn(row);
          ++num_read_rows;
        }
      }
      m_comm.log(log_level::info, "Finished reading file " + name);
    } catch (const std::exception &e) {
      m_comm.log(log_level::error,
                 "Error while reading file " + name + ": " + e.what());
      m_comm.cerr("Error reading Parquet file: ", name, ": ", e.what());
      throw;
    }

    return num_read_rows;
  }

  // Read all values of a row group of a column using
  // parquet::TypedColumnReader. Returns a vector of parquet_type_variant
  template <parquet::Type::type T>
  std::vector<parquet_type_variant> typed_row_group_read(
      parquet::ColumnReader &column_reader) {
    using physical_type_t = parquet::PhysicalType<T>;
    using typed_reader_t  = parquet::TypedColumnReader<physical_type_t>;
    using value_type      = typename physical_type_t::c_type;

    auto *typed_reader = static_cast<typed_reader_t *>(&column_reader);
    std::vector<parquet_type_variant> read_values;
    // Read all the rows in the column
    while (typed_reader->HasNext()) {
      value_type value;
      // Read one value at a time. The number of rows read is returned.
      // values_read contains the number of non-null rows
      int64_t values_read = 0;
      // Memo: Somehow it is needed to get this value from ReadBatch() when
      // reading ByteArray? data If not, the reader fails.
      int16_t    definition_level = 0;
      const auto rows_read        = typed_reader->ReadBatch(
          1, &definition_level, nullptr, &value, &values_read);

      // Ensure only one value is read
      if (rows_read != 1) {
        std::cerr << "Error: read " << rows_read
                  << " rows (expected to read only one row)." << std::endl;
        throw std::runtime_error("Error reading Parquet file");
      }

      if (values_read == 0) {
        // Null value
        read_values.emplace_back(std::monostate{});
      } else {
        if constexpr (std::is_same_v<value_type, parquet::ByteArray>) {
          // Convert to std::string_view first as ByteArray has a conversion
          // operator to std::string_view
          read_values.emplace_back(
              std::string(static_cast<std::string_view>(value)));
        } else {
          read_values.push_back(value);
        }
      }
    }

    return read_values;
  }

  ygm::comm               &m_comm;
  file_list                m_file_list;
  std::vector<stdfs::path> m_local_files;
#ifdef BUILD_ARROW
  std::vector<s3_object_info> m_local_s3_objects;
#endif
  std::vector<column_schema_type> m_col_schema;
  std::string                     m_schema_string;
  size_t                          m_num_files{0};  // #of all files
  size_t                          m_num_rows{0};   // #of all rows
};
}  // namespace ygm::io
