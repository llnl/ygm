// Copyright 2019-2025 Lawrence Livermore National Security, LLC and other YGM
// Project Developers. See the top-level COPYRIGHT file for details.
//
// SPDX-License-Identifier: MIT

#undef NDEBUG

#include <filesystem>
#include <fstream>
#include <string>
#include <ygm/comm.hpp>
#include <ygm/container/counting_set.hpp>
#include <ygm/io/line_parser.hpp>

namespace fs = std::filesystem;

void test_line_parser_files(ygm::comm&, const std::vector<std::string>&);
void test_line_parser_directory(ygm::comm&, const std::string&, size_t);
void test_whole_file_assignment(ygm::comm&);

int main(int argc, char** argv) {
  ygm::comm world(&argc, &argv);

  {
    test_line_parser_files(world, {"data/short.txt"});
    test_line_parser_files(world, {"data/loremipsum/loremipsum_0.txt"});
    test_line_parser_files(world, {"data/loremipsum/loremipsum_0.txt",
                                   "data/loremipsum/loremipsum_1.txt"});
    test_line_parser_files(world, {"data/loremipsum/loremipsum_0.txt",
                                   "data/loremipsum/loremipsum_1.txt",
                                   "data/loremipsum/loremipsum_2.txt"});
    test_line_parser_files(world, {"data/loremipsum/loremipsum_0.txt",
                                   "data/loremipsum/loremipsum_1.txt",
                                   "data/loremipsum/loremipsum_2.txt",
                                   "data/loremipsum/loremipsum_3.txt"});
    test_line_parser_files(
        world,
        {"data/loremipsum/loremipsum_0.txt", "data/loremipsum/loremipsum_1.txt",
         "data/loremipsum/loremipsum_2.txt", "data/loremipsum/loremipsum_3.txt",
         "data/loremipsum/loremipsum_4.txt"});
    test_line_parser_files(world, {"data/loremipsum_large.txt"});
    test_line_parser_files(
        world,
        {"data/loremipsum/loremipsum_0.txt", "data/loremipsum/loremipsum_1.txt",
         "data/loremipsum/loremipsum_2.txt", "data/loremipsum/loremipsum_3.txt",
         "data/loremipsum/loremipsum_4.txt", "data/loremipsum_large.txt"});

    test_line_parser_directory(world, "data/loremipsum", 270);
    test_line_parser_directory(world, "data/loremipsum/", 270);
  }

  test_whole_file_assignment(world);

  // A custom checker can reject a file that the default checker would read.
  {
    size_t checked{0};
    ygm::io::line_parser parser(
        world, {"data/short.txt"}, false, true, "",
        [&checked](const fs::path& p) {
          ++checked;
          return p.filename() != "short.txt";
        });
    size_t lines{0};
    parser.for_all([&lines](const std::string&) { ++lines; });
    YGM_ASSERT_RELEASE(ygm::sum(checked, world) == 1);
    YGM_ASSERT_RELEASE(ygm::sum(lines, world) == 0);
  }

  return 0;
}

void test_whole_file_assignment(ygm::comm& comm) {
  const std::string path = "test_line_parser_whole_file.txt";
  // Exceed the old 8 MiB granularity so a byte-range partitioner would split
  // this file when multiple ranks are available.
  const std::string record(512 * 1024, 'x');
  constexpr size_t  record_count = 17;
  if (comm.rank0()) {
    std::ofstream output(path);
    for (size_t i = 0; i < record_count; ++i) {
      if (i != 0) output << '\n';
      output << record;
    }
    output.close();
    YGM_ASSERT_RELEASE(output.good());
  }
  comm.barrier();

  ygm::io::line_parser parser(comm, {path});
  size_t                local_count{0};
  parser.for_all([&](const std::string& line) {
    YGM_ASSERT_RELEASE(line == record);
    ++local_count;
  });
  YGM_ASSERT_RELEASE(ygm::sum(local_count, comm) == record_count);
  YGM_ASSERT_RELEASE(ygm::sum<int>(local_count != 0, comm) == 1);
  if (comm.rank0()) fs::remove(path);
}

void test_line_parser_files(ygm::comm&                      comm,
                            const std::vector<std::string>& files) {
  //
  // Read in each line into a distributed set
  ygm::container::counting_set<std::string> line_set_to_test_for_all(comm);
  ygm::container::counting_set<std::string> line_set_to_test_iterators(comm);
  size_t                                    line_count_for_all{0};
  size_t                                    line_count_iterators{0};
  ygm::io::line_parser                      bfr(comm, files);
  bfr.for_all([&line_set_to_test_for_all,
               &line_count_for_all](const std::string& line) {
    ++line_count_for_all;
    line_set_to_test_for_all.async_insert(line);
  });

  for (const auto& line : bfr) {
    ++line_count_iterators;
    line_set_to_test_iterators.async_insert(line);
  }

  //
  // Read each line sequentially
  ygm::container::counting_set<std::string> line_set(comm);
  std::set<std::string>                     line_set_sequential;
  for (const auto& f : files) {
    std::ifstream ifs(f.c_str());
    YGM_ASSERT_RELEASE(ifs.good());
    std::string line;
    while (std::getline(ifs, line)) {
      line_set.async_insert(line);
      line_set_sequential.insert(line);
    }
  }

  YGM_ASSERT_RELEASE(line_set.size() == line_set_sequential.size());
  // comm.cout0(line_set.size(), " =? ", line_set_to_test.size());
  YGM_ASSERT_RELEASE(line_set.size() == line_set_to_test_for_all.size());
  // YGM_ASSERT_RELEASE(line_set == line_set_to_test_for_all);
  YGM_ASSERT_RELEASE(line_set.size() == line_set_to_test_iterators.size());
  // YGM_ASSERT_RELEASE(line_set == line_set_to_test_iterators);
  YGM_ASSERT_RELEASE(ygm::sum(line_count_for_all, comm) ==
                     ygm::sum(line_count_iterators, comm));
}

void test_line_parser_directory(ygm::comm& comm, const std::string& dir,
                                size_t unique_line_count) {
  //
  // Read in each line into a distributed set
  ygm::container::counting_set<std::string> line_set_to_test_for_all(comm);
  ygm::container::counting_set<std::string> line_set_to_test_iterators(comm);
  size_t                                    line_count_for_all{0};
  size_t                                    line_count_iterators{0};
  ygm::io::line_parser                      bfr(comm, {dir});
  bfr.for_all([&line_set_to_test_for_all,
               &line_count_for_all](const std::string& line) {
    ++line_count_for_all;
    line_set_to_test_for_all.async_insert(line);
  });

  for (const auto& line : bfr) {
    ++line_count_iterators;
    line_set_to_test_iterators.async_insert(line);
  }

  YGM_ASSERT_RELEASE(unique_line_count == line_set_to_test_for_all.size());
  YGM_ASSERT_RELEASE(unique_line_count == line_set_to_test_iterators.size());
  YGM_ASSERT_RELEASE(line_count_for_all == line_count_iterators);
}
