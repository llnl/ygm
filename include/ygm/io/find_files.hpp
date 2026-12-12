// Copyright 2019-2026 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <queue>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef BUILD_ARROW
#include <arrow/filesystem/s3fs.h>
#include <arrow/result.h>
#endif

#include <ygm/comm.hpp>

namespace ygm::io {

namespace stdfs = std::filesystem;

/// @todo Remove accessibility tag after adding system checks/tests to determine
enum class accessibility_tag { distributed, local };

/**
 * @brief Finds regular files and applies optional filters
 *
 * Adapted from line_parser::check_paths
 *
 * @param stringpaths Vector of paths to check
 * @param recursive True if directory traversal should be recursive
 * @param remove_duplicates True if duplicate entries should be removed
 * @param extension Non-empty if all files found should end in this string
 * @param good_file_checker Optional predicate applied after the regular-file
 * and extension checks
 */
inline std::vector<std::pair<stdfs::path, accessibility_tag>> find_files(
    ygm::comm& comm, const std::vector<std::string>& stringpaths,
    bool recursive, bool remove_duplicates = true,
    const std::string&                             extension = "",
    const std::function<bool(const stdfs::path&)>& good_file_checker =
        nullptr) {
  std::vector<std::pair<stdfs::path, accessibility_tag>> paths;

  auto is_file_good = [&](const stdfs::path& p) {
    if (!stdfs::is_regular_file(p)) {
      return false;
    }
    if (!extension.empty() && p.extension() != extension) {
      comm.cout("WARNING: incorrect extension: ", p);
      return false;
    }
    if (good_file_checker) {
      return good_file_checker(p);
    }
    return true;
  };

  for (const std::string& strp : stringpaths) {
    if (strp.starts_with("local://")) {
      if (comm.layout().local_id() == 0) {
        stdfs::path p(strp.substr(8));  // Remove prefix
        if (stdfs::exists(p)) {
          if (is_file_good(p)) {
            paths.push_back(std::make_pair(p, accessibility_tag::local));
          } else if (stdfs::is_directory(p)) {
            if (recursive) {
              //
              // If a directory & user requested recursive
              const std::filesystem::recursive_directory_iterator end;
              for (std::filesystem::recursive_directory_iterator itr{p};
                   itr != end; itr++) {
                if (is_file_good(itr->path())) {
                  paths.push_back(
                      std::make_pair(itr->path(), accessibility_tag::local));
                }
              }
            } else {
              //
              // If a directory & user did not request recursive
              const std::filesystem::directory_iterator end;
              for (std::filesystem::directory_iterator itr{p}; itr != end;
                   itr++) {
                if (is_file_good(itr->path())) {
                  paths.push_back(
                      std::make_pair(itr->path(), accessibility_tag::local));
                }
              }
            }
          }
        }
      }
    } else {
      // Assign distributed files to rank 0 for splitting
      if (comm.rank0()) {
        stdfs::path p(strp);
        if (stdfs::exists(p)) {
          if (is_file_good(p)) {
            paths.push_back(std::make_pair(p, accessibility_tag::distributed));
          } else if (stdfs::is_directory(p)) {
            if (recursive) {
              //
              // If a directory & user requested recursive
              const std::filesystem::recursive_directory_iterator end;
              for (std::filesystem::recursive_directory_iterator itr{p};
                   itr != end; itr++) {
                if (is_file_good(itr->path())) {
                  paths.push_back(std::make_pair(
                      itr->path(), accessibility_tag::distributed));
                }
              }
            } else {
              //
              // If a directory & user did not request recursive
              const std::filesystem::directory_iterator end;
              for (std::filesystem::directory_iterator itr{p}; itr != end;
                   itr++) {
                if (is_file_good(itr->path())) {
                  paths.push_back(std::make_pair(
                      itr->path(), accessibility_tag::distributed));
                }
              }
            }
          }
        }
      }
    }
  }

  //
  // Remove duplicate paths
  std::sort(paths.begin(), paths.end());
  if (remove_duplicates) {
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
  }
  return paths;
}

#ifdef BUILD_ARROW
/**
 * @brief Find S3 objects from URIs naming objects or trailing-slash prefixes.
 *
 * @param world Communicator used for rank-labelled output and warnings from
 * every calling rank.
 * @param filesystem Initialized S3 filesystem with access to the requested
 * buckets.
 * @param s3_uris URIs of the form s3://<bucket_name>/<object_key>. The bucket
 * and key must be nonempty, and the key cannot start with '/'. URIs can refer
 * to different buckets. A key ending in '/' is treated as a prefix.
 * @param recursive Include nested objects when expanding prefixes.
 * @param remove_duplicates Sort and deduplicate the complete result.
 * @param extension Literal, case-sensitive suffix filter; empty disables it.
 * @return (bucket name, object key) pairs for the matching objects.
 * @details This is a non-collective operation. Argument order and duplicates
 * are preserved by default; each prefix's results are sorted by key. Invalid,
 * missing, or unverifiable inputs generate warnings and are skipped.
 */
inline std::vector<std::pair<std::string, std::string>> find_s3_files(
    ygm::comm& world, arrow::fs::S3FileSystem& filesystem,
    const std::vector<std::string>& s3_uris, bool recursive = false,
    bool remove_duplicates = false, const std::string& extension = "") {
  bool all_found         = true;
  auto matches_extension = [&extension](const std::string& key) {
    return extension.empty() || key.ends_with(extension);
  };
  constexpr std::string_view                       s3_scheme = "s3://";
  std::vector<std::pair<std::string, std::string>> found_objects;
  found_objects.reserve(s3_uris.size());
  for (const auto& uri : s3_uris) {
    const auto separator = uri.find('/', s3_scheme.size());
    if (!uri.starts_with(s3_scheme) || separator == std::string::npos ||
        separator == s3_scheme.size() || separator + 1 == uri.size() ||
        uri[separator + 1] == '/') {
      world.cerr("WARNING: Invalid S3 URI: ", uri,
                 "; expected s3://<bucket_name>/<object_key>.");
      all_found = false;
      continue;
    }

    const auto bucket_name =
        uri.substr(s3_scheme.size(), separator - s3_scheme.size());
    const auto object_key = uri.substr(separator + 1);
    // Arrow expects bucket/key, without the s3:// scheme.
    const std::string object_path = bucket_name + "/" + object_key;
    try {
      if (object_key.ends_with('/')) {
        arrow::fs::FileSelector selector;
        selector.base_dir        = object_path;
        selector.recursive       = recursive;
        selector.allow_not_found = true;
        auto objects_result      = filesystem.GetFileInfo(selector);
        if (!objects_result.ok()) {
          world.cerr("WARNING: Could not list S3 prefix s3://", object_path,
                     ": ", objects_result.status().ToString());
          all_found = false;
          continue;
        }

        auto& objects = *objects_result;
        std::sort(objects.begin(), objects.end(),
                  arrow::fs::FileInfo::ByPath());
        bool matched = false;
        for (const auto& object : objects) {
          // Arrow may also return synthetic directories. Match the complete
          // requested prefix, including '/', rather than a similar key name.
          if (object.IsFile() && object.path().starts_with(object_path) &&
              (recursive || object.path().find('/', object_path.size()) ==
                                std::string::npos) &&
              matches_extension(object.path())) {
            world.cout("s3://", object.path(), " (", object.size(), " bytes)");
            found_objects.emplace_back(
                bucket_name, object.path().substr(bucket_name.size() + 1));
            matched = true;
          }
        }
        if (!matched) {
          world.cerr("WARNING: No objects found with S3 prefix s3://",
                     object_path, extension.empty() ? "" : " and extension ",
                     extension);
          all_found = false;
        }
        continue;
      }

      // Explicit keys excluded by the filter do not require an S3 lookup.
      if (!matches_extension(object_key)) {
        continue;
      }
      auto info_result = filesystem.GetFileInfo(object_path);
      if (!info_result.ok()) {
        world.cerr("WARNING: Could not verify s3://", object_path, ": ",
                   info_result.status().ToString());
        all_found = false;
      } else if (info_result->type() == arrow::fs::FileType::NotFound) {
        world.cerr("WARNING: S3 object not found: s3://", object_path);
        all_found = false;
      } else if (!info_result->IsFile()) {
        world.cerr("WARNING: S3 path is not a readable object: s3://",
                   object_path);
        all_found = false;
      } else {
        world.cout("s3://", object_path, " (", info_result->size(), " bytes)");
        found_objects.emplace_back(bucket_name, object_key);
      }
    } catch (const std::exception& error) {
      world.cerr("WARNING: Could not verify s3://", object_path, ": ",
                 error.what());
      all_found = false;
    }
  }
  if (!all_found) {
    world.cerr("WARNING: One or more S3 URIs were invalid, missing, had no ",
               "matching objects, or could not be verified.");
  }
  if (remove_duplicates) {
    std::sort(found_objects.begin(), found_objects.end());
    found_objects.erase(std::unique(found_objects.begin(), found_objects.end()),
                        found_objects.end());
  }
  return found_objects;
}
#endif  // BUILD_ARROW

//============================================================================
/// Discovers inputs and assigns whole filesystem files to ranks. Construction
/// is collective across the communicator, which must outlive the file list.
//============================================================================
class file_list {
 public:
  //==========================================================================
  file_list(ygm::comm& comm, const std::vector<std::string>& stringpaths,
            bool recursive, bool remove_duplicates = true,
            const std::string&                             extension = "",
            const std::function<bool(const stdfs::path&)>& good_file_checker =
                nullptr)
      : m_comm(comm),
        m_paths(find_files(comm, stringpaths, recursive, remove_duplicates,
                           extension, good_file_checker)),
        m_local_files() {}

#ifdef BUILD_ARROW
  //==========================================================================
  /// @todo missing user-defined good_file_checker
  file_list(ygm::comm& world, arrow::fs::S3FileSystem& filesystem,
            const std::vector<std::string>& paths_or_uris,
            bool recursive = false, bool remove_duplicates = false,
            const std::string& extension = "")
      : m_comm(world), m_local_files() {
    std::vector<std::string> file_paths;
    std::vector<std::string> s3_uris;
    for (const auto& path_or_uri : paths_or_uris) {
      if (path_or_uri.starts_with("s3://")) {
        s3_uris.push_back(path_or_uri);
      } else {
        file_paths.push_back(path_or_uri);
      }
    }

    m_paths =
        find_files(world, file_paths, recursive, remove_duplicates, extension);
    m_s3_objects = find_s3_files(world, filesystem, s3_uris, recursive,
                                 remove_duplicates, extension);
  }
#endif  // BUILD_ARROW

  //==========================================================================
  void partition_files() {
    m_local_files.clear();
    auto local_files = m_comm.make_ygm_ptr(m_local_files);

    auto assign_files = [&](accessibility_tag scope, int rank_count,
                            auto rank_at) {
      std::vector<std::pair<std::uintmax_t, const stdfs::path*>> files;
      for (const auto& [path, accessibility] : m_paths) {
        if (accessibility != scope) {
          continue;
        }
        std::error_code error;
        const auto      size = stdfs::file_size(path, error);
        if (error) {
          m_comm.cerr("WARNING: Could not determine size of ", path, ": ",
                      error.message());
        }
        // Still assign an empty file or one whose size could not be read.
        files.emplace_back(error || size == 0 ? 1 : size, &path);
      }
      if (files.empty()) {
        return;
      }
      std::stable_sort(
          files.begin(), files.end(),
          [](const auto& a, const auto& b) { return a.first > b.first; });

      // Assign larger files first to the least-loaded eligible rank.
      using rank_load = std::pair<std::uintmax_t, int>;
      std::priority_queue<rank_load, std::vector<rank_load>,
                          std::greater<rank_load>>
          loads;
      for (int rank = 0; rank < rank_count; ++rank) {
        loads.emplace(0, rank_at(rank));
      }
      for (const auto& [size, path] : files) {
        auto [load, rank] = loads.top();
        loads.pop();
        m_comm.async(
            rank,
            [](ygm::ygm_ptr<std::vector<stdfs::path>> destination,
               const std::string& path) { destination->emplace_back(path); },
            local_files, path->string());
        loads.emplace(load + size, rank);
      }
    };

    if (m_comm.rank0()) {
      assign_files(accessibility_tag::distributed, m_comm.size(),
                   [](int rank) { return rank; });
    }
    if (m_comm.layout().local_id() == 0) {
      const auto& local_ranks = m_comm.layout().local_ranks();
      assign_files(accessibility_tag::local, m_comm.layout().local_size(),
                   [&local_ranks](int index) { return local_ranks[index]; });
    }
    // Deliver all assignments before returning to the caller.
    m_comm.barrier();
  }

 private:
  ygm::comm&                                             m_comm;
  std::vector<std::pair<stdfs::path, accessibility_tag>> m_paths;
  std::vector<stdfs::path>                               m_local_files;

#ifdef BUILD_ARROW
  std::vector<std::pair<std::string, std::string>> m_s3_objects;
#endif  // BUILD_ARROW
};

}  // namespace ygm::io