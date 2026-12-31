// Copyright 2026 The QLever Authors, in particular:
//
// 2026 Pascal Keßler <kesslerp@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// You may not use this file except in compliance with the Apache 2.0 License,
// which can be found in the `LICENSE` file at the root of the QLever project.

#include <absl/strings/str_cat.h>

#include <array>
#include <cstddef>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "../test/util/AllocatorTestHelpers.h"
#include "../test/util/IdTestHelpers.h"
#include "../test/util/IndexTestHelpers.h"
#include "../test/util/LocalVocabEntryTestHelpers.h"
#include "../test/util/LocalVocabTestHelpers.h"
#include "backports/algorithm.h"
#include "engine/Result.h"
#include "engine/idTable/IdTable.h"
#include "infrastructure/Benchmark.h"
#include "util/Algorithm.h"
#include "util/CancellationHandle.h"
#include "util/Log.h"
#include "util/joinAlgorithms/IndexNestedLoopJoin.h"

namespace ad_benchmark {
namespace {

using namespace ad_utility::testing;
using joinAlgorithms::indexNestedLoop::IndexNestedLoopJoin;

constexpr size_t numLeftRows = 100'000;
constexpr size_t numRightRows = 1'000'000;
constexpr size_t repetitions = 10;

// The inputs of a join on their only column. The left one is sorted, the right
// one is not.
struct Inputs {
  std::shared_ptr<const Result> left_;
  std::shared_ptr<const Result> right_;
};

// A result with the `ids` as its only column.
std::shared_ptr<const Result> makeResult(const std::vector<Id>& ids) {
  IdTable table{1, makeAllocator()};
  table.resize(ids.size());
  ql::ranges::copy(ids, table.getColumn(0).begin());
  return std::make_shared<const Result>(
      std::move(table), qlm::vector<ColumnIndex>{makeAllocator()},
      makeLocalVocab());
}

// The `Id`s `makeId(i)` for all left rows `i`.
template <typename MakeId>
std::vector<Id> makeIds(MakeId makeId) {
  return ad_utility::transform(ql::views::iota(size_t{0}, numLeftRows),
                               std::move(makeId));
}

// The inputs with the sorted `leftIds`, and with random elements of
// `rightValues` on the right side.
Inputs makeInputs(const std::vector<Id>& leftIds,
                  const std::vector<Id>& rightValues) {
  AD_CONTRACT_CHECK(ql::ranges::is_sorted(leftIds));
  std::mt19937_64 random{42};
  std::vector<Id> rightIds;
  rightIds.reserve(numRightRows);
  for (size_t i = 0; i < numRightRows; ++i) {
    rightIds.push_back(rightValues[random() % rightValues.size()]);
  }
  return {makeResult(leftIds), makeResult(rightIds)};
}

// Sorted and distinct `Id`s, of which 1 % are words from a local vocabulary, in
// the middle between integers and blank nodes. The words live as long as
// `getLocalVocabId` (see `makeGetLocalVocabId`).
//
// NOTE: The first step of each binary search then finds a `LocalVocabIndex`, so
// this measures the slow path of the search.
template <typename GetLocalVocabId>
std::vector<Id> makeIdsWithLocalVocab(const GetLocalVocabId& getLocalVocabId) {
  constexpr size_t numWords = numLeftRows / 100;
  constexpr size_t numInts = (numLeftRows - numWords) / 2;
  const auto& context = getQec()->getLocalVocabContext();
  return makeIds([&](size_t i) {
    if (i < numInts) {
      return IntId(i);
    }
    if (i < numInts + numWords) {
      return getLocalVocabId(LocalVocabEntry::literalWithoutQuotes(
          absl::StrCat("word", i), context));
    }
    return BlankNodeId(i);
  });
}

// The join of the `inputs` on their only column.
IndexNestedLoopJoin makeJoin(const Inputs& inputs) {
  qlm::vector<std::array<ColumnIndex, 2>> joinColumns{makeAllocator()};
  joinColumns.push_back({0, 0});
  return {std::move(joinColumns), inputs.left_, inputs.right_,
          std::make_shared<ad_utility::CancellationHandle<>>()};
}

// Compute the `OPTIONAL` join of the `inputs`, and return the number of rows.
size_t optionalJoin(const Inputs& inputs) {
  size_t numRows = 0;
  // Compute the result as one table, where both inputs and the result have only
  // the join column.
  for (const auto& [table, localVocab] :
       makeJoin(inputs).computeOptionalJoin(true, 1, 1, true)) {
    numRows += table.numRows();
  }
  return numRows;
}

// Mark the left rows that have a match, as `MINUS` and `EXISTS` do, and return
// their number.
size_t leftExistence(const Inputs& inputs) {
  auto hasMatch = makeJoin(inputs).computeLeftExistance();
  return static_cast<size_t>(ql::ranges::count(hasMatch, 1));
}

}  // namespace

// Measure the `IndexNestedLoopJoin`, which looks up each row of the unsorted
// right input with a binary search in the sorted left input. The cases differ
// in how a search ends: without a match, with one or many equal rows, or in the
// slow path for a `LocalVocabIndex`.
//
// NOTE: The left input is small enough for the caches, so the time mostly
// depends on the steps of the search. The benchmark calls the same functions as
// the operations and not only the search, because the compiler can inline the
// search into these large functions, and then has fewer registers for it.
class IndexNestedLoopJoinBenchmark : public BenchmarkInterface {
 public:
  std::string name() const final {
    return "Index nested loop join (OPTIONAL, MINUS, and EXISTS with one "
           "unsorted input)";
  }

  BenchmarkResults runAllBenchmarks() final {
    BenchmarkResults results{};
    auto evenInts = makeIds([](size_t i) { return IntId(2 * i); });
    auto oddInts = makeIds([](size_t i) { return IntId(2 * i + 1); });
    auto duplicates = makeIds([](size_t i) { return IntId(i / 100); });
    auto getLocalVocabId = makeGetLocalVocabId();
    auto withLocalVocab = makeIdsWithLocalVocab(getLocalVocabId);
    Inputs noMatch = makeInputs(evenInts, oddInts);
    Inputs oneMatch = makeInputs(evenInts, evenInts);
    Inputs manyMatches = makeInputs(duplicates, duplicates);
    Inputs localVocabMatch = makeInputs(withLocalVocab, withLocalVocab);

    auto add = [](auto& group, const std::string& name, const Inputs& inputs,
                  auto join) {
      group.addMeasurement(name, [&inputs, join] {
        size_t numRows = 0;
        for (size_t i = 0; i < repetitions; ++i) {
          numRows += join(inputs);
        }
        AD_LOG_INFO << "Rows " << numRows << std::endl;
      });
    };
    const std::string suffix = ", 100 thousand and 1 million rows x 10";

    auto& optional = results.addGroup("OPTIONAL" + suffix);
    add(optional, "no match", noMatch, optionalJoin);
    add(optional, "one match", oneMatch, optionalJoin);
    add(optional, "one match, 1 % LocalVocabIndex", localVocabMatch,
        optionalJoin);

    // The 100 matches per row are only measured here, `OPTIONAL` would mostly
    // measure writing the 100 million result rows.
    auto& existence = results.addGroup("MINUS and EXISTS" + suffix);
    add(existence, "no match", noMatch, leftExistence);
    add(existence, "one match", oneMatch, leftExistence);
    add(existence, "100 matches", manyMatches, leftExistence);
    add(existence, "one match, 1 % LocalVocabIndex", localVocabMatch,
        leftExistence);
    return results;
  }
};

AD_REGISTER_BENCHMARK(IndexNestedLoopJoinBenchmark);

}  // namespace ad_benchmark
