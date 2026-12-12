// Copyright 2019-2026 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <vector>

#include <arrow/filesystem/s3fs.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/util/uri.h>
#include <ygm/comm.hpp>

namespace ygm::io {

/**
 * @brief Verify access to a bucket using an existing S3 filesystem.
 *
 * @param filesystem Initialized S3 filesystem.
 * @param bucket Bucket name without s3:// or an object path.
 * @return OK if the bucket is accessible, or an error.
 * @details This is a non-collective operation. GetFileInfo on a bucket-only
 * path performs a bucket metadata request without reading objects. The caller
 * must keep Arrow S3 support active throughout the request.
 */
inline arrow::Status check_s3_bucket_access(arrow::fs::S3FileSystem& filesystem,
                                            const std::string&       bucket) {
  // Arrow S3 paths are "bucket/key", not "s3://bucket/key".
  auto info_result = filesystem.GetFileInfo(bucket);
  if (!info_result.ok()) {
    return info_result.status();
  }
  if (!info_result->IsDirectory()) {
    return arrow::Status::IOError("S3 bucket was not found: ", bucket);
  }

  return arrow::Status::OK();
}

/**
 * @brief Find S3 objects from explicit keys and trailing-slash prefixes.
 *
 * @param world Communicator used for rank-labelled output and warnings from
 * every calling rank.
 * @param filesystem Initialized S3 filesystem.
 * @param bucket Bucket name; the filesystem is not bound to a bucket.
 * @param object_keys Bucket-relative keys or prefixes ending in /.
 * @param extension Literal, case-sensitive suffix filter; empty disables it.
 * @param recursive Include nested objects when expanding prefixes.
 * @param remove_duplicates Sort and deduplicate the complete result.
 * @return Bucket-relative keys for the matching objects.
 * @details This is a non-collective operation. Argument order and duplicates
 * are preserved by default; each prefix's results are sorted by key. Missing or
 * unverifiable inputs generate warnings and are skipped.
 */
inline std::vector<std::string> find_s3_objects(
    ygm::comm& world, arrow::fs::S3FileSystem& filesystem,
    const std::string& bucket, const std::vector<std::string>& object_keys,
    const std::string& extension = "", bool recursive = false,
    bool remove_duplicates = false) {
  bool all_found         = true;
  auto matches_extension = [&extension](const std::string& key) {
    return extension.empty() || key.ends_with(extension);
  };
  std::vector<std::string> found_keys;
  found_keys.reserve(object_keys.size());
  for (const auto& key : object_keys) {
    const std::string object_path = bucket + "/" + key;
    try {
      if (key.ends_with('/')) {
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
            found_keys.push_back(object.path().substr(bucket.size() + 1));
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
      if (!matches_extension(key)) {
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
        found_keys.push_back(key);
      }
    } catch (const std::exception& error) {
      world.cerr("WARNING: Could not verify s3://", object_path, ": ",
                 error.what());
      all_found = false;
    }
  }
  if (!all_found) {
    world.cerr("WARNING: One or more S3 objects or prefixes were missing, ",
               "had no matching objects, or could not be verified.");
  }
  if (remove_duplicates) {
    std::sort(found_keys.begin(), found_keys.end());
    found_keys.erase(std::unique(found_keys.begin(), found_keys.end()),
                     found_keys.end());
  }
  return found_keys;
}

}  // namespace ygm::io