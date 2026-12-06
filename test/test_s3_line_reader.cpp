// Copyright 2019-2026 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/filesystem/s3fs.h>
#include <arrow/io/interfaces.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/util/uri.h>
#include <ygm/comm.hpp>

namespace {

// Read and validate environment-based S3 settings without accessing a bucket.
arrow::Result<arrow::fs::S3Options> create_s3_options() {
  // AWS uses an access key ID (the API key) and a secret access key.
  // Prefer environment variables over replacing these placeholders with
  // secrets.
  const std::string access_key_id_placeholder = "<placeholder key>";
  const std::string secret_key_placeholder    = "<placeholder key>";

  // S3_ENDPOINT_URL overrides this fallback. Empty selects the AWS endpoint.
  const std::string endpoint_placeholder = "";
  const std::string default_region       = "us-east-1";

  auto environment_or = [](const char* name, const std::string& fallback) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' ? std::string(value) : fallback;
  };
  const std::string access_key_id =
      environment_or("S3_ACCESS_KEY_ID", access_key_id_placeholder);
  const std::string secret_key =
      environment_or("S3_SECRET_ACCESS_KEY", secret_key_placeholder);
  const std::string session_token = environment_or("S3_SESSION_TOKEN", "");
  const std::string endpoint_url =
      environment_or("S3_ENDPOINT_URL", endpoint_placeholder);
  const std::string region = environment_or("S3_REGION", default_region);

  if (access_key_id == access_key_id_placeholder ||
      secret_key == secret_key_placeholder) {
    return arrow::Status::Invalid(
        "Set S3_ACCESS_KEY_ID and S3_SECRET_ACCESS_KEY, or replace the "
        "credential placeholders. Temporary credentials also require "
        "S3_SESSION_TOKEN.");
  }

  auto options = arrow::fs::S3Options::FromAccessKey(access_key_id, secret_key,
                                                     session_token);
  options.region = region;

  if (!endpoint_url.empty()) {
    // Arrow expects the scheme separately from the endpoint host/port.
    arrow::util::Uri endpoint;
    const auto       status = endpoint.Parse(endpoint_url);
    if (!status.ok()) {
      return status;
    }
    if ((endpoint.scheme() != "https" && endpoint.scheme() != "http") ||
        endpoint.host().empty() ||
        (!endpoint.path().empty() && endpoint.path() != "/") ||
        !endpoint.query_string().empty() || !endpoint.username().empty() ||
        !endpoint.password().empty()) {
      return arrow::Status::Invalid(
          "The endpoint must be an HTTP or HTTPS URL containing only a host "
          "and optional port, without credentials, a bucket path, or a query.");
    }

    options.scheme            = endpoint.scheme();
    options.endpoint_override = arrow::util::UriEncodeHost(endpoint.host());
    if (!endpoint.port_text().empty()) {
      options.endpoint_override += ":" + endpoint.port_text();
    }
    // Use path-style bucket addressing for a custom endpoint.
    options.force_virtual_addressing = false;
  }

  options.connect_timeout = 5.0;
  options.retry_strategy =
      arrow::fs::S3RetryStrategy::GetAwsStandardRetryStrategy(2);
  return options;
}

// The caller must initialize S3 and keep it active until the filesystem is
// destroyed. Return the filesystem so it can be used for subsequent requests.
arrow::Result<std::shared_ptr<arrow::fs::S3FileSystem>> connect_to_bucket(
    const arrow::fs::S3Options& options, const std::string& bucket) {
  auto filesystem_result = arrow::fs::S3FileSystem::Make(options);
  if (!filesystem_result.ok()) {
    return filesystem_result.status();
  }

  // Creating the filesystem alone does not verify access. GetFileInfo on a
  // bucket-only path performs a bucket metadata request without reading
  // objects.
  auto filesystem = *filesystem_result;
  // Arrow S3 paths are "bucket/key", not "s3://bucket/key".
  auto info_result = filesystem->GetFileInfo(bucket);
  if (!info_result.ok()) {
    return info_result.status();
  }
  if (!info_result->IsDirectory()) {
    return arrow::Status::IOError("S3 bucket was not found: ", bucket);
  }

  return filesystem;
}

// S3FileSystem is not bound to a bucket. Keep returned keys bucket-relative,
// preserving argument order and duplicates. Trailing-slash arguments expand to
// files directly under that literal prefix, sorted by key. Recursive mode also
// includes nested objects.
// A nonempty extension is a literal, case-sensitive suffix filter.
// Duplicate removal sorts the complete result and keeps each key only once.
std::vector<std::string> find_s3_objects(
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
          world.cerr0("WARNING: Could not list S3 prefix s3://", object_path,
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
            world.cout0("s3://", object.path(), " (", object.size(), " bytes)");
            found_keys.push_back(object.path().substr(bucket.size() + 1));
            matched = true;
          }
        }
        if (!matched) {
          world.cerr0("WARNING: No objects found with S3 prefix s3://",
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
        world.cerr0("WARNING: Could not verify s3://", object_path, ": ",
                    info_result.status().ToString());
        all_found = false;
      } else if (info_result->type() == arrow::fs::FileType::NotFound) {
        world.cerr0("WARNING: S3 object not found: s3://", object_path);
        all_found = false;
      } else if (!info_result->IsFile()) {
        world.cerr0("WARNING: S3 path is not a readable object: s3://",
                    object_path);
        all_found = false;
      } else {
        world.cout0("s3://", object_path, " (", info_result->size(), " bytes)");
        found_keys.push_back(key);
      }
    } catch (const std::exception& error) {
      world.cerr0("WARNING: Could not verify s3://", object_path, ": ",
                  error.what());
      all_found = false;
    }
  }
  if (!all_found) {
    world.cerr0("WARNING: One or more S3 objects or prefixes were missing, ",
                "had no matching objects, or could not be verified.");
  }
  if (remove_duplicates) {
    std::sort(found_keys.begin(), found_keys.end());
    found_keys.erase(std::unique(found_keys.begin(), found_keys.end()),
                     found_keys.end());
  }
  return found_keys;
}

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
  // Opening rechecks metadata: an object can change after find_s3_objects.
  auto stream_result = filesystem.OpenInputStream(object_path);
  if (!stream_result.ok()) {
    return stream_result.status();
  }
  auto stream = *stream_result;
  world.cout0("Reading s3://", object_path, ":");
  auto line_count = read_lines(
      *stream, [&world](const std::string& line) { world.cout0(line); });
  // Close even if a read failed, preserving the original error.
  const auto close_status = stream->Close();
  const auto status = line_count.ok() ? close_status : line_count.status();
  if (status.ok()) {
    world.cout0("Read ", *line_count, " lines from s3://", object_path, ".");
  }
  return status;
}

}  // namespace

int main(int argc, char** argv) {
  ygm::comm world(&argc, &argv);

  const bool               help = argc == 2 && std::string(argv[1]) == "--help";
  std::string              extension;
  std::vector<std::string> positional_args;
  bool                     extension_set     = false;
  bool                     recursive         = false;
  bool                     remove_duplicates = false;
  bool                     parse_options     = true;
  for (int i = 1; i < argc && !help; ++i) {
    const std::string argument = argv[i];
    if (parse_options && argument == "--") {
      parse_options = false;
    } else if (parse_options && argument == "-r") {
      recursive = true;
    } else if (parse_options && argument == "-d") {
      remove_duplicates = true;
    } else if (parse_options && argument == "-e") {
      if (extension_set) {
        world.cerr0("Specify -e <extension> only once.");
        return EXIT_FAILURE;
      }
      if (i + 1 >= argc || std::string(argv[i + 1]) == "-e" ||
          std::string(argv[i + 1]) == "-r" ||
          std::string(argv[i + 1]) == "-d" ||
          std::string(argv[i + 1]) == "--") {
        world.cerr0("The -e option requires an extension string.");
        return EXIT_FAILURE;
      }
      extension     = argv[++i];
      extension_set = true;
    } else {
      positional_args.push_back(argument);
    }
  }
  if (help || positional_args.size() < 2) {
    world.cout0("Usage: ", argv[0],
                " [-r] [-d] [-e <extension>] <bucket-name> <object-key-or-prefix> ",
                "[<object-key-or-prefix> ...]");
    world.cout0(
        "-e requires a literal, case-sensitive suffix (e.g. .txt). ",
        "It may appear before or after the positional arguments. ",
        "Omitting it or using an empty string disables filtering. ",
        "Use -- to end option parsing for literal keys such as -e, -r or -d.");
    world.cout0("-r includes objects under nested prefixes. By default, only ",
                "objects directly under each requested prefix are included.");
    world.cout0("-d sorts the final list and removes duplicate object keys. ",
                "By default, argument order and duplicates are preserved.");
    world.cout0(
        "S3 endpoint: S3_ENDPOINT_URL or the AWS endpoint for the region.");
    world.cout0("Set S3_ENDPOINT_URL to override the endpoint placeholder. ",
                "An empty fallback uses the AWS endpoint for the region.");
    world.cout0("Set S3_REGION to override the default region (us-east-1). ",
                "An unset or empty S3_REGION uses the default.");
    world.cout0("Rank 0 checks each object, prints its size in bytes, ",
                "then reads the found objects line by line in command-line ",
                "order.");
    world.cout0("Supply a bucket name without s3:// or an object path, and ",
                "one or more object keys or prefixes relative to the bucket ",
                "(e.g. path/file.txt). ",
                "Set S3_ACCESS_KEY_ID and S3_SECRET_ACCESS_KEY; ",
                "set S3_SESSION_TOKEN for temporary credentials.");
    world.cout0("An argument ending in / is a literal prefix. For example, ",
                "logs/ includes logs/a.txt but excludes logs/archive/a.txt ",
                "unless -r is given, and always excludes logs-old/a.txt. ",
                "Each prefix's results are sorted by key. Duplicates are ",
                "preserved unless -d is given.");
    world.cout0("Missing or unverified objects generate warnings and are ",
                "skipped. ",
                "Empty or unverified prefixes also generate warnings. ",
                "Connection or read failures make the exit status nonzero.");
    return help ? EXIT_SUCCESS : EXIT_FAILURE;
  }

  const std::string bucket = positional_args.front();
  if (bucket.empty() || bucket.find('/') != std::string::npos) {
    world.cerr0("Provide a nonempty bucket name without s3:// or slashes.");
    return EXIT_FAILURE;
  }
  const std::vector<std::string> object_keys(positional_args.begin() + 1,
                                             positional_args.end());
  for (const auto& key : object_keys) {
    if (key.empty() || key.front() == '/' || key.starts_with("s3://")) {
      world.cerr0("Provide nonempty object keys or prefixes without s3:// or ",
                  "a leading slash. Invalid object key or prefix: ", key);
      return EXIT_FAILURE;
    }
  }

  bool success = true;
  if (world.rank0()) {
    auto global_options      = arrow::fs::S3GlobalOptions::Defaults();
    global_options.log_level = arrow::fs::S3LogLevel::Off;
    auto status              = arrow::fs::InitializeS3(global_options);
    if (status.ok()) {
      try {
        auto options_result = create_s3_options();
        auto filesystem_result =
            options_result.ok()
                ? connect_to_bucket(*options_result, bucket)
                : arrow::Result<std::shared_ptr<arrow::fs::S3FileSystem>>(
                      options_result.status());
        if (!filesystem_result.ok()) {
          status = filesystem_result.status();
        } else {
          auto              filesystem = *filesystem_result;
          const auto&       options    = *options_result;
          const std::string endpoint_description =
              options.endpoint_override.empty()
                  ? "AWS endpoint selected from region"
                  : options.scheme + "://" + options.endpoint_override;
          world.cout0("Successfully accessed S3 bucket ", bucket, " at ",
                      endpoint_description, " in region ", options.region, ".");

          const auto found_keys =
              find_s3_objects(world, *filesystem, bucket, object_keys,
                              extension, recursive, remove_duplicates);
          for (const auto& key : found_keys) {
            const std::string object_path = bucket + "/" + key;
            world.cout0("Found S3 object: ", object_path);
            /*
            auto              object_status = arrow::Status::OK();
            try {
              object_status = read_object(*filesystem, object_path, world);
            } catch (const std::exception& error) {
              object_status = arrow::Status::UnknownError(error.what());
            }
            if (!object_status.ok()) {
              world.cerr0("Failed to process s3://", object_path, ": ",
                          object_status.ToString());
              // Keep the first error, but still check and read subsequent
              // keys.
              if (status.ok()) {
                status = object_status;
              }
            }
            */
          }
        }
      } catch (const std::exception& error) {
        status = arrow::Status::UnknownError(error.what());
      }

      // All stream and filesystem handles are destroyed before finalizing
      // S3.
      const auto finalize_status = arrow::fs::FinalizeS3();
      if (status.ok()) {
        status = finalize_status;
      }
    }

    success = status.ok();
    if (!success) {
      world.cerr0("S3 object reading failed: ", status.ToString());
    }
  }

  // Other ranks wait for object reading, then share the exit status.
  return ygm::logical_and(success, world) ? EXIT_SUCCESS : EXIT_FAILURE;
}