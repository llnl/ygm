// Copyright 2019-2026 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#include <array>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/filesystem/s3fs.h>
#include <arrow/io/interfaces.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <ygm/comm.hpp>
#include <ygm/detail/ygm_ptr.hpp>
#include <ygm/io/find_files.hpp>
#include <ygm/io/s3_utils.hpp>

#include "s3_test_utils.hpp"

namespace {

// Read in chunks rather than issuing an S3 request for every character or line.
// Only the read buffer and the current line are retained in memory.
template <typename Function>
arrow::Result<size_t> read_lines(arrow::io::InputStream& stream, Function fn) {
  std::array<char, 64 * 1024> buffer;
  std::string                 line;
  size_t                      line_count{0};

  auto emit_line = [&]() {
    // Match ygm::io::line_parser's handling of CRLF line endings.
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    fn(line);
    ++line_count;
    line.clear();
  };

  while (true) {
    auto read_result = stream.Read(buffer.size(), buffer.data());
    if (!read_result.ok()) {
      return read_result.status();
    }
    if (*read_result == 0) {
      // A trailing newline does not create an extra line at EOF.
      if (!line.empty()) {
        emit_line();
      }
      return line_count;
    }

    const std::string_view chunk(buffer.data(),
                                 static_cast<size_t>(*read_result));
    size_t                 begin{0};
    while (true) {
      const auto newline = chunk.find('\n', begin);
      if (newline == std::string_view::npos) {
        line.append(chunk.substr(begin));
        break;
      }
      line.append(chunk.substr(begin, newline - begin));
      emit_line();
      begin = newline + 1;
    }
  }
}

arrow::Status read_object(arrow::fs::S3FileSystem& filesystem,
                          const std::string& object_path, ygm::comm& world) {
  // Opening rechecks metadata: an object can change after discovery.
  auto stream_result = filesystem.OpenInputStream(object_path);
  if (!stream_result.ok()) {
    return stream_result.status();
  }
  auto stream = *stream_result;
  world.cout("Reading s3://", object_path, ":");
  // Consume every line without printing its contents; report the count below.
  auto line_count = read_lines(*stream, [](const std::string&) {});
  // Close even if a read failed, preserving the original error.
  const auto close_status = stream->Close();
  const auto status = line_count.ok() ? close_status : line_count.status();
  if (status.ok()) {
    world.cout("Read ", *line_count, " lines from s3://", object_path, ".");
  }
  return status;
}

}  // namespace

int main(int argc, char** argv) {
  ygm::comm world(&argc, &argv);

  const bool  help      = argc == 2 && std::string_view(argv[1]) == "--help";
  bool        recursive = false;
  bool        remove_duplicates = false;
  std::string extension;
  std::string bucket;
  std::vector<std::string> s3_uris;

  std::string parse_error;
  bool        parse_options = true;
  bool        extension_set = false;
  for (int i = 1; i < argc && !help && parse_error.empty(); ++i) {
    const std::string_view argument = argv[i];
    if (parse_options && argument == "--") {
      parse_options = false;
    } else if (parse_options && argument == "-r") {
      recursive = true;
    } else if (parse_options && argument == "-d") {
      remove_duplicates = true;
    } else if (parse_options && argument == "-e") {
      if (extension_set) {
        parse_error = "Specify -e <extension> only once.";
      } else if (i + 1 == argc) {
        parse_error = "The -e option requires an extension.";
      } else {
        const std::string_view next = argv[i + 1];
        if (next == "-r" || next == "-d" || next == "-e" || next == "--") {
          parse_error = "The -e option requires an extension.";
        } else {
          extension     = argv[++i];
          extension_set = true;
        }
      }
    } else if (bucket.empty()) {
      if (argument.empty() || argument.find('/') != std::string_view::npos) {
        parse_error =
            "Provide a nonempty bucket name without s3:// or slashes.";
      } else {
        bucket = argument;
      }
    } else if (argument.empty() || argument.front() == '/' ||
               argument.starts_with("s3://")) {
      parse_error =
          "Provide nonempty bucket-relative keys or prefixes without "
          "s3:// or a leading slash: " +
          std::string(argument);
    } else {
      s3_uris.push_back("s3://" + bucket + "/" + std::string(argument));
    }
  }

  if (!help && parse_error.empty() && s3_uris.empty()) {
    parse_error = "Provide a bucket and at least one object key or prefix.";
  }
  if (help || !parse_error.empty()) {
    if (!parse_error.empty()) {
      world.cerr(parse_error);
    }
    world.cout("Usage: ", argv[0],
               " [-r] [-d] [-e <extension>] <bucket> <key-or-prefix> ...");
    world.cout("-r: recurse into prefixes ending in /. ",
               "-d: sort and remove duplicate keys. ",
               "-e: literal, case-sensitive suffix (e.g. .txt); ",
               "an empty suffix or no -e disables filtering.");
    world.cout("Options may appear before or after positional arguments. ",
               "Use -- to stop option parsing. Use --help to show this help.");
    world.cout("Use bucket-relative keys without s3:// or a leading slash. ",
               "A trailing / expands a prefix; without -r, only its direct ",
               "objects are included. Argument order and duplicates are ",
               "preserved unless -d is supplied.");
    world.cout("Set S3_ACCESS_KEY_ID and S3_SECRET_ACCESS_KEY; ",
               "set S3_SESSION_TOKEN for temporary credentials. ",
               "S3_ENDPOINT_URL selects a custom endpoint; ",
               "S3_REGION defaults to us-east-1.");
    world.cout("Every rank checks bucket access and discovers objects. ",
               "Rank 0 distributes its keys round robin. Each rank reads its ",
               "assignments and reports per-object line counts.");
    world.cout("Missing or unverifiable inputs are warned about and skipped. ",
               "Setup or reading failures return a nonzero exit status.");
    return help ? EXIT_SUCCESS : EXIT_FAILURE;
  }

  using s3_objects = std::vector<std::pair<std::string, std::string>>;
  bool                                   s3_initialized = false;
  std::shared_ptr<arrow::fs::S3FileSystem> filesystem;
  std::vector<ygm::io::s3_object_info>     found_objects;
  s3_objects                             assigned_objects;

  bool success = ygm::io::run_s3_step(world, "InitializeS3", [&]() {
    auto options      = arrow::fs::S3GlobalOptions::Defaults();
    options.log_level = arrow::fs::S3LogLevel::Off;
    auto status       = arrow::fs::InitializeS3(options);
    s3_initialized    = status.ok();
    return status;
  });

  if (success) {
    success = ygm::io::run_s3_step(world, "create_s3_filesystem", [&]() {
      auto result = ygm::io::create_s3_filesystem();
      if (!result.ok()) {
        return result.status();
      }
      filesystem                = *result;
      const auto        options = filesystem->options();
      const std::string endpoint =
          options.endpoint_override.empty()
              ? "AWS endpoint selected from region"
              : options.scheme + "://" + options.endpoint_override;
      world.cout("S3 endpoint: ", endpoint, "; region: ", options.region);
      return arrow::Status::OK();
    });
  }

  if (success) {
    success = ygm::io::run_s3_step(world, "check_s3_bucket_access", [&]() {
      auto status = ygm::io::check_s3_bucket_access(*filesystem, bucket);
      if (status.ok()) {
        world.cout("Successfully accessed S3 bucket ", bucket, ".");
      }
      return status;
    });
  }

  if (success) {
    success = ygm::io::run_s3_step(world, "find_s3_uris", [&]() {
      found_objects = ygm::io::find_s3_uris(
          world, *filesystem, s3_uris, recursive, remove_duplicates, extension);
      world.cout("Found ", found_objects.size(), " matching S3 objects.");
      return arrow::Status::OK();
    });
  }

  if (success) {
    // Register all local vectors before rank 0 sends assignment batches.
    auto assignments_ptr = world.make_ygm_ptr(assigned_objects);
    success = ygm::io::run_s3_step(world, "assign_s3_objects", [&]() {
      if (world.rank0()) {
        std::vector<s3_objects> assignments(world.size());
        for (size_t i = 0; i < found_objects.size(); ++i) {
          const auto& object = found_objects[i];
          assignments[i % world.size()].emplace_back(object.bucket, object.key);
        }
        for (int rank = 0; rank < world.size(); ++rank) {
          world.cout("Assigning ", assignments[rank].size(),
                     " S3 objects to rank ", rank, ".");
          world.async(
              rank,
              [](ygm::ygm_ptr<s3_objects> destination,
                 const s3_objects& objects) { *destination = objects; },
              assignments_ptr, assignments[rank]);
        }
      }
      // run_s3_step's full barrier completes delivery before reading starts.
      return arrow::Status::OK();
    });
  }

  if (success) {
    success = ygm::io::run_s3_step(world, "read_assigned_s3_objects", [&]() {
      world.cout("Received ", assigned_objects.size(), " assigned S3 objects.");
      auto status = arrow::Status::OK();
      for (const auto& [bucket_name, key] : assigned_objects) {
        const std::string object_path   = bucket_name + "/" + key;
        auto              object_status = arrow::Status::OK();
        try {
          object_status = read_object(*filesystem, object_path, world);
        } catch (const std::exception& error) {
          object_status = arrow::Status::UnknownError(error.what());
        } catch (...) {
          object_status = arrow::Status::UnknownError("Non-standard exception");
        }
        if (!object_status.ok()) {
          world.cerr("Failed to read s3://", object_path, ": ",
                     object_status.ToString());
          // Keep the first error, but attempt every assigned object.
          if (status.ok()) {
            status = object_status;
          }
        }
      }
      return status;
    });
  }

  // All ranks clean up, even if preparation or an object read failed.
  const bool cleanup_success = ygm::io::run_s3_step(world, "FinalizeS3", [&]() {
    filesystem.reset();
    return s3_initialized ? arrow::fs::FinalizeS3() : arrow::Status::OK();
  });

  return success && cleanup_success ? EXIT_SUCCESS : EXIT_FAILURE;
}
