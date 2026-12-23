// Copyright 2019-2025 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <locale>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <ygm/comm.hpp>
#include <ygm/container/detail/base_iteration.hpp>
#include <ygm/io/find_files.hpp>
#include <ygm/utility/assert.hpp>

#ifdef BUILD_ARROW
#include <arrow/buffer.h>
#include <arrow/io/interfaces.h>

#include <stdexcept>
#include <string_view>
#endif

namespace ygm::io {

namespace stdfs = std::filesystem;

/**
 * @brief Distributed text parsing with whole-file assignments.
 */
class line_parser : public ygm::container::detail::base_iteration_value<
                        line_parser, std::tuple<std::string>> {
 public:
  using for_all_args = std::tuple<std::string>;

  /**
   * @brief Collectively discover and assign whole files to ranks.
   *
   * @param comm Communicator to use for communication
   * @param stringpaths Vector of paths to files to read
   * @param recursive True if directory traversal should be recursive
   * @param remove_duplicates True if duplicate paths should be removed
   * @param extension Optional file extension filter
   * @param good_file_checker Predicate to accept a file; defaults to checking
   * whether it can be opened for reading
   *
   * @todo Replace extension with a regular expression that needs to be satisfied.
   */
  line_parser(ygm::comm& comm, const std::vector<std::string>& stringpaths,
              bool recursive = false, bool remove_duplicates = true,
              const std::string&                             extension = "",
              const std::function<bool(const stdfs::path&)>& good_file_checker =
                  default_good_file_checker)
      : m_comm(comm),
        m_file_list(comm, stringpaths, recursive, remove_duplicates, extension,
                    good_file_checker) {}

#ifdef BUILD_ARROW
  /**
   * @brief Discover and independently assign whole files and whole S3 objects.
   *
   * Collective on comm. Each rank supplies a non-null shared pointer to an
   * initialized S3 filesystem. The parser shares ownership of the filesystem;
   * its iterators must not outlive the parser. Rank 0 discovers S3 objects; all
   * ranks must be able to read their assignments. The custom checker applies
   * only to filesystem paths.
   *
   * @todo Replace extension with a regular expression that needs to be satisfied.
   */
  line_parser(ygm::comm& comm,
              std::shared_ptr<arrow::fs::S3FileSystem> filesystem,
              const std::vector<std::string>& paths_or_uris,
              bool recursive = false, bool remove_duplicates = true,
              const std::string&                             extension = "",
              const std::function<bool(const stdfs::path&)>& good_file_checker =
                  default_good_file_checker)
      : m_comm(comm),
        m_file_list(comm, std::move(filesystem), paths_or_uris, recursive,
                    remove_duplicates, extension, good_file_checker) {}
#endif

 private:
  static bool default_good_file_checker(const stdfs::path& p) {
    std::ifstream ifs(p);
    return ifs.good();
  }

#ifdef BUILD_ARROW
  // Keep a chunk of the object and assemble one line at a time.
  class s3_line_stream {
   public:
    void open(arrow::fs::S3FileSystem& filesystem,
              const s3_object_info&    object) {
      m_path      = object.bucket + "/" + object.key;
      auto stream = filesystem.OpenInputStream(m_path);
      check_status(stream.status());
      m_stream = std::move(*stream);
    }

    bool is_open() const { return static_cast<bool>(m_stream); }

    bool getline(std::string& line) {
      line.clear();
      while (true) {
        if (m_remaining.empty()) {
          auto buffer = m_stream->Read(1024 * 1024);
          check_status(buffer.status());
          m_buffer = std::move(*buffer);
          if (m_buffer->size() == 0) {
            check_status(m_stream->Close());
            m_stream.reset();
            m_buffer.reset();
            // Return a final unterminated line, but not an extra line at EOF.
            return !line.empty();
          }
          m_remaining = static_cast<std::string_view>(*m_buffer);
        }
        const auto newline = m_remaining.find('\n');
        line.append(m_remaining.substr(0, newline));
        if (newline != std::string_view::npos) {
          m_remaining.remove_prefix(newline + 1);
          return true;
        }
        m_remaining = {};
      }
    }

   private:
    void check_status(const arrow::Status& status) const {
      if (!status.ok()) {
        throw std::runtime_error("Cannot read s3://" + m_path + ": " +
                                 status.ToString());
      }
    }

    std::string                             m_path;
    std::shared_ptr<arrow::io::InputStream> m_stream;
    std::shared_ptr<arrow::Buffer>          m_buffer;
    std::string_view                        m_remaining;
  };
#endif

 public:
  class iterator {
   public:
    using iterator_category = std::input_iterator_tag;
    using value_type        = std::string;
    using difference_type   = std::ptrdiff_t;
    using pointer           = const std::string*;
    using reference         = const std::string&;

    iterator() = default;  // sentinel/end iterator

    reference operator*() const { return m_impl->current_line; }
    pointer   operator->() const { return &m_impl->current_line; }

    iterator& operator++() {
      m_impl->advance();
      return *this;
    }

    // Post-increment still yields a single-pass iterator: the returned
    // copy shares state with *this, so only use the *this object going
    // forward (standard input_iterator caveat).
    iterator operator++(int) {
      iterator tmp = *this;
      ++(*this);
      return tmp;
    }

    friend bool operator==(const iterator& a, const iterator& b) {
      bool a_end = !a.m_impl || !a.m_impl->valid;
      bool b_end = !b.m_impl || !b.m_impl->valid;
      if (a_end || b_end) return a_end == b_end;
      return a.m_impl == b.m_impl;
    }
    friend bool operator!=(const iterator& a, const iterator& b) {
      return !(a == b);
    }

    bool valid() { return m_impl->valid; }

   private:
    friend class line_parser;

    struct impl {
      const std::vector<stdfs::path>* files{nullptr};
      size_t                          next_file{0};
      std::ifstream                   ifs;
      bool                            first_line_of_file{false};
      bool                            skip_first_line{false};
      std::string                     current_line;
      bool                            valid{false};

#ifdef BUILD_ARROW
      arrow::fs::S3FileSystem*           s3_filesystem{nullptr};
      const std::vector<s3_object_info>* s3_objects{nullptr};
      size_t                             next_s3_object{0};
      s3_line_stream                     s3_stream;

      bool read_s3_line() {
        while (s3_objects != nullptr) {
          if (!s3_stream.is_open()) {
            if (next_s3_object == s3_objects->size()) {
              return false;
            }
            s3_stream.open(*s3_filesystem, (*s3_objects)[next_s3_object++]);
            first_line_of_file = true;
          }
          if (s3_stream.getline(current_line)) {
            return true;
          }
        }
        return false;
      }
#endif

      bool read_file_line() {
        while (true) {
          if (ifs.is_open() && std::getline(ifs, current_line)) {
            return true;
          }
          // Current file (if any) is exhausted; move to the next one.
          if (ifs.is_open()) ifs.close();
          if (next_file == files->size()) {
            return false;
          }
          ifs.open((*files)[next_file++]);
          YGM_ASSERT_RELEASE(ifs.good());
          ifs.imbue(std::locale::classic());
          first_line_of_file = true;
        }
      }

      // Consume filesystem assignments first, followed by whole S3 objects.
      void advance() {
        while (read_file_line()
#ifdef BUILD_ARROW
               || read_s3_line()
#endif
        ) {
          if (!current_line.empty() && current_line.back() == '\r') {
            current_line.pop_back();
          }
          const bool skip    = first_line_of_file && skip_first_line;
          first_line_of_file = false;
          if (!skip) {
            valid = true;
            return;
          }
        }
        valid = false;
      }
    };

    explicit iterator(std::shared_ptr<impl> impl) : m_impl(std::move(impl)) {}

    std::shared_ptr<impl> m_impl;
  };

  using const_iterator = iterator;

  /**
   * @brief Executes a user function for every line in a set of files.
   *
   * @tparam Function functor type
   * @param fn User function to execute
   */
  template <typename Function>
  void for_all(Function fn) {
    for (const auto& line : *this) {
      fn(line);
    }
  }

  std::string read_first_line() {
    std::string line;
    const auto& paths = m_file_list.paths();
    if (m_comm.rank0() && !paths.empty()) {
      std::ifstream ifs(paths.front().first);
      std::getline(ifs, line);
    }
#ifdef BUILD_ARROW
    if (auto* filesystem = m_file_list.s3_filesystem()) {
      const auto& s3_objects = m_file_list.s3_objects();
      std::string read_error;
      if (m_comm.rank0() && paths.empty() && !s3_objects.empty()) {
        try {
          s3_line_stream stream;
          stream.open(*filesystem, s3_objects.front());
          stream.getline(line);
          if (!line.empty() && line.back() == '\r') {
            line.pop_back();
          }
        } catch (const std::exception& error) {
          read_error = error.what();
        }
      }
      auto result = m_comm.mpi_bcast(
          std::make_pair(std::move(line), std::move(read_error)), 0);
      if (!result.second.empty()) {
        throw std::runtime_error(result.second);
      }
      return std::move(result.first);
    }
#endif
    return m_comm.mpi_bcast(line, 0, m_comm.get_mpi_comm());
  }

  void set_skip_first_line(bool skip_first) { m_skip_first_line = skip_first; }

  ygm::comm& comm() { return m_comm; }

  const ygm::comm& comm() const { return m_comm; }

  /**
   * @brief Returns a lazy, single-pass iterator to the first line assigned
   * to this rank.
   * @details The iterator borrows the parser's assignments and must not
   * outlive the parser.
   */
  iterator begin() const {
    /// @note partition_files(); and partition_s3_objects() happened earlier.
    /// A partition member function could be added to file_list class and called
    /// here instead of happening during construction.
    auto impl             = std::make_shared<iterator::impl>();
    impl->files           = &m_file_list.local_files();
    impl->skip_first_line = m_skip_first_line;
#ifdef BUILD_ARROW
    if (auto* filesystem = m_file_list.s3_filesystem()) {
      impl->s3_filesystem = filesystem;
      impl->s3_objects    = &m_file_list.local_s3_objects();
    }
#endif
    impl->advance();
    return iterator(impl);
  }

  /**
   * @brief Returns the past-the-end sentinel iterator.
   */
  iterator end() const { return iterator(); }

 private:
  ygm::comm& m_comm;
  file_list  m_file_list;
  bool       m_skip_first_line{false};
};

}  // namespace ygm::io
