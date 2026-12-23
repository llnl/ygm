// Copyright 2019-2025 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#undef NDEBUG

#include <arrow/buffer.h>
#include <arrow/io/interfaces.h>
#include <arrow/result.h>
#include <filesystem>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <ygm/comm.hpp>
#include <ygm/container/counting_set.hpp>
#include <ygm/io/line_parser.hpp>
#include "s3_test_utils.hpp"

namespace fs = std::filesystem;

void test_line_parser_s3_objects(
    ygm::comm&, const std::shared_ptr<arrow::fs::S3FileSystem>&,
    const std::vector<std::string>&);
void test_line_parser_s3_prefix(ygm::comm&,
                                std::shared_ptr<arrow::fs::S3FileSystem>,
                                const std::string&, size_t);

int main(int argc, char** argv) {
  ygm::comm world(&argc, &argv);

  auto options      = arrow::fs::S3GlobalOptions::Defaults();
  options.log_level = arrow::fs::S3LogLevel::Off;
  auto status       = arrow::fs::InitializeS3(options);
  YGM_ASSERT_RELEASE(status.ok());

  auto result = ygm::io::create_s3_filesystem();
  if (!result.ok()) {
    std::cout << result.status().message() << std::endl;
  }
  YGM_ASSERT_RELEASE(result.ok());
  auto filesystem = std::move(*result);

  {
    test_line_parser_s3_objects(world, filesystem,
                                {"s3://ygm/test/data/short.txt"});
    test_line_parser_s3_objects(
        world, filesystem, {"s3://ygm/test/data/loremipsum/loremipsum_0.txt"});
    test_line_parser_s3_objects(
        world, filesystem,
        {"s3://ygm/test/data/loremipsum/loremipsum_0.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_1.txt"});
    test_line_parser_s3_objects(
        world, filesystem,
        {"s3://ygm/test/data/loremipsum/loremipsum_0.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_1.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_2.txt"});
    test_line_parser_s3_objects(
        world, filesystem,
        {"s3://ygm/test/data/loremipsum/loremipsum_0.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_1.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_2.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_3.txt"});
    test_line_parser_s3_objects(
        world, filesystem,
        {"s3://ygm/test/data/loremipsum/loremipsum_0.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_1.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_2.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_3.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_4.txt"});
    test_line_parser_s3_objects(world, filesystem,
                                {"s3://ygm/test/data/loremipsum_large.txt"});
    test_line_parser_s3_objects(
        world, filesystem,
        {"s3://ygm/test/data/loremipsum/loremipsum_0.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_1.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_2.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_3.txt",
         "s3://ygm/test/data/loremipsum/loremipsum_4.txt",
         "s3://ygm/test/data/loremipsum_large.txt"});

    // test_line_parser_s3_prefix(world, *filesystem,
    // "s3://ygm/test/data/loremipsum", 270);
    test_line_parser_s3_prefix(world, *filesystem,
                               "s3://ygm/test/data/loremipsum/", 270);
  }

  // The mixed-input constructor's custom checker applies only to filesystem
  // paths, not S3 objects.
  /*
  {
    size_t               checked{0};
    ygm::io::line_parser parser(world, filesystem,
  {"s3://ygm/test/data/short.txt"}, false, true, "", [&checked](const fs::path&
  p) {
                                  ++checked;
                                  return p.filename() != "short.txt";
                                });
    size_t               lines{0};
    parser.for_all([&lines](const std::string&) { ++lines; });
    YGM_ASSERT_RELEASE(ygm::sum(checked, world) == 1);
    YGM_ASSERT_RELEASE(ygm::sum(lines, world) == 0);
  }
  */

  // The prefix scan moves the caller's last owner into the parser. It must
  // keep the filesystem alive during reading and release it before shutdown.
  std::weak_ptr<arrow::fs::S3FileSystem> filesystem_lifetime = filesystem;
  test_line_parser_s3_prefix(world, std::move(filesystem),
                             "s3://ygm/test/data/loremipsum/", 270);
  YGM_ASSERT_RELEASE(filesystem_lifetime.expired());
  auto res = arrow::fs::FinalizeS3();
  if (!res.ok()) {
    return 1;
  }
  return 0;
}

void test_line_parser_s3_objects(
    ygm::comm& comm, const std::shared_ptr<arrow::fs::S3FileSystem>& filesystem,
    const std::vector<std::string>& s3_uris) {
  //
  // Read in each line into a distributed set
  ygm::container::counting_set<std::string> line_set_to_test_for_all(comm);
  ygm::container::counting_set<std::string> line_set_to_test_iterators(comm);
  size_t                                    line_count_for_all{0};
  size_t                                    line_count_iterators{0};
  ygm::io::line_parser                      bfr(comm, filesystem, s3_uris);
  bfr.for_all([&line_set_to_test_for_all,
               &line_count_for_all](const std::string& line) {
    ++line_count_for_all;
    line_set_to_test_for_all.async_insert(line);
  });

  for (const auto& line : bfr) {
    ++line_count_iterators;
    line_set_to_test_iterators.async_insert(line);
  }

  // Read each small fixture once on rank 0. Use Arrow and std::getline
  // directly so the expected results do not depend on line_parser's reader.
  ygm::container::counting_set<std::string> expected_lines(comm);
  size_t                                    expected_count{0};
  const bool                                read_ok =
      ygm::io::run_s3_step(comm, "Read S3 reference lines", [&] {
        if (comm.rank0()) {
          // line_parser deduplicates explicit object URIs by default.
          const std::set<std::string> unique_uris(s3_uris.begin(),
                                                  s3_uris.end());
          for (const auto& uri : unique_uris) {
            constexpr std::string_view scheme = "s3://";
            if (!uri.starts_with(scheme)) {
              return arrow::Status::Invalid("Expected an S3 URI: ", uri);
            }
            // Arrow expects bucket/key, not s3://bucket/key.
            ARROW_ASSIGN_OR_RAISE(
                auto file, filesystem->OpenInputFile(uri.substr(scheme.size())));
            ARROW_ASSIGN_OR_RAISE(auto size, file->GetSize());
            ARROW_ASSIGN_OR_RAISE(auto contents, file->Read(size));
            ARROW_RETURN_NOT_OK(file->Close());
            if (contents->size() != size) {
              return arrow::Status::IOError("Short read for ", uri);
            }

            std::istringstream input(contents->ToString());
            std::string        line;
            while (std::getline(input, line)) {
              if (!line.empty() && line.back() == '\r') {
                line.pop_back();
              }
              expected_lines.async_insert(line);
              ++expected_count;
            }
          }
        }
        return arrow::Status::OK();
      });
  YGM_ASSERT_RELEASE(read_ok);

  // The reference read's barrier completes all counting_set updates.
  bool same_counts =
      expected_lines.local_size() == line_set_to_test_for_all.local_size() &&
      expected_lines.local_size() == line_set_to_test_iterators.local_size();
  expected_lines.local_for_all([&](const std::string& line, auto count) {
    same_counts = same_counts &&
                  line_set_to_test_for_all.local_count(line) == count &&
                  line_set_to_test_iterators.local_count(line) == count;
  });
  YGM_ASSERT_RELEASE(ygm::logical_and(same_counts, comm));
  const auto total_expected = ygm::sum(expected_count, comm);
  YGM_ASSERT_RELEASE(ygm::sum(line_count_for_all, comm) == total_expected);
  YGM_ASSERT_RELEASE(ygm::sum(line_count_iterators, comm) == total_expected);
}

void test_line_parser_s3_prefix(
    ygm::comm& comm, std::shared_ptr<arrow::fs::S3FileSystem> filesystem,
    const std::string& prefix, size_t unique_line_count) {
  //
  // Read in each line into a distributed set
  ygm::container::counting_set<std::string> line_set_to_test_for_all(comm);
  ygm::container::counting_set<std::string> line_set_to_test_iterators(comm);
  size_t                                    line_count_for_all{0};
  size_t                                    line_count_iterators{0};
  ygm::io::line_parser bfr(comm, std::move(filesystem), {prefix});
  comm.cout("Prefix = ", prefix);
  bfr.for_all([&line_set_to_test_for_all,
               &line_count_for_all](const std::string& line) {
    ++line_count_for_all;
    line_set_to_test_for_all.async_insert(line);
  });

  comm.cout("Prefix = ", prefix);
  for (const auto& line : bfr) {
    ++line_count_iterators;
    line_set_to_test_iterators.async_insert(line);
  }

  comm.cout("Prefix test for_all: expected/actual: ", unique_line_count, "/",
            line_set_to_test_for_all.size(), ", prefix=", prefix);
  comm.cout("Prefix test iter : expected/actual: ", unique_line_count, "/",
            line_set_to_test_iterators.size(), ", prefix=", prefix);
  YGM_ASSERT_RELEASE(unique_line_count == line_set_to_test_for_all.size());
  YGM_ASSERT_RELEASE(unique_line_count == line_set_to_test_iterators.size());
  YGM_ASSERT_RELEASE(line_count_for_all == line_count_iterators);
}
