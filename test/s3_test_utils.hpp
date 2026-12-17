// Copyright 2019-2026 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <arrow/filesystem/s3fs.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/util/uri.h>
#include <ygm/comm.hpp>
#include <ygm/detail/ygm_ptr.hpp>
#include <ygm/io/s3_utils.hpp>

namespace ygm::io {

/**
 * @brief Read and validate environment-based S3 settings without accessing a
 * bucket, and create an S3 filesystem from those settings.
 *
 * @return A filesystem for subsequent requests, or an error if credentials are
 * missing of the endpoint is invalid.
 *
 * @details Reads S3_ACCESS_KEY_ID, S3_SECRET_ACCESS_KEY, S3_SESSION_TOKEN,
 * S3_ENDPOINT_URL, and S3_REGION. The default region is us-east-1; an unset or
 * empty endpoint uses the AWS endpoint for the region.
 *
 * @details This is a non-collective operation. The caller must initialize Arrow
 * S3 support and keep it active until the returned filesystem is destroyed.
 * Creating the filesystem does not verify access to any bucket.
 */
inline arrow::Result<std::shared_ptr<arrow::fs::S3FileSystem>>
create_s3_filesystem() {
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

  return arrow::fs::S3FileSystem::Make(options);
}

// Test-only command-line handling and collective S3 reader orchestration.

/**
 * @brief Execute a local S3 step, synchronize, and combine success across
 * ranks.
 * @details All ranks must call this collectively in the same order. The local
 * operation returns arrow::Status and should not contain collectives.
 * Exceptions are converted to errors before all ranks reach the barrier.
 */
template <typename Function>
inline bool run_s3_step(ygm::comm& world, const char* name,
                        Function operation) {
  auto status = arrow::Status::OK();
  try {
    status = operation();
  } catch (const std::exception& error) {
    status = arrow::Status::UnknownError(error.what());
  } catch (...) {
    status = arrow::Status::UnknownError("Non-standard exception");
  }
  if (status.ok()) {
    world.cout(name, " completed.");
  } else {
    world.cerr(name, " failed: ", status.ToString());
  }

  world.barrier();
  const bool local_success  = status.ok();
  bool       global_success = false;
  YGM_ASSERT_MPI(MPI_Allreduce(&local_success, &global_success, 1, MPI_C_BOOL,
                               MPI_LAND, world.get_mpi_comm()));
  return global_success;
}

}  // namespace ygm::io