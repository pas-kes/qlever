// Copyright 2026 The QLever Authors, in particular:
//
// 2026 Pascal Keßler <kesslerp@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// You may not use this file except in compliance with the Apache 2.0 License,
// which can be found in the `LICENSE` file at the root of the QLever project.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "../test/engine/ValuesForTesting.h"
#include "../test/util/IndexTestHelpers.h"
#include "engine/operation/OrderBy.h"
#include "engine/sparqlExpressions/AggregateExpression.h"
#include "engine/sparqlExpressions/LiteralExpression.h"
#include "engine/sparqlExpressions/NaryExpression.h"
#include "engine/sparqlExpressions/RelationalExpressions.h"
#include "engine/sparqlExpressions/SparqlExpression.h"
#include "infrastructure/Benchmark.h"
#include "util/DateYearDuration.h"

namespace ad_benchmark {

namespace {

using namespace sparqlExpression;
using sparqlExpression::detail::CountExpression;
using sparqlExpression::detail::MaxExpression;
using sparqlExpression::detail::MinExpression;
using sparqlExpression::detail::SumExpression;

constexpr size_t numRows = 1'000'000;
constexpr size_t repetitions = 20;

// A table with `numRows` rows and the columns `?int` (integers from 1000
// distinct values), `?int2` (the same shifted by one row), `?mixed` (integers
// and blank nodes alternating), `?date` (dates from 200 years), `?double`
// (doubles from 1000 distinct values), and `?numeric` (integers and doubles
// alternating).
struct ExpressionContext {
  QueryExecutionContext* qec = ad_utility::testing::getQec("");
  VariableToColumnMap variableToColumnMap{qec->getAllocator()};
  LocalVocab localVocab{qec->getAllocator()};
  IdTable table{qec->getAllocator()};
  EvaluationContext context{
      *qec,
      variableToColumnMap,
      table.asStaticView<0>(),
      qec->getAllocator(),
      localVocab,
      std::make_shared<ad_utility::CancellationHandle<>>()};

  ExpressionContext() {
    table.setNumColumns(6);
    for (size_t i = 0; i < numRows; ++i) {
      auto value = static_cast<int64_t>(i % 1000);
      Id mixed = i % 2 == 0 ? Id::makeFromInt(value)
                            : Id::makeFromBlankNodeIndex(BlankNodeIndex::make(
                                  static_cast<uint64_t>(i)));
      Id date = Id::makeFromDate(
          DateYearOrDuration{Date{static_cast<int>(1900 + value % 200), 1, 1}});
      Id asDouble = Id::makeFromDouble(static_cast<double>(value) + 0.5);
      table.push_back({Id::makeFromInt(value),
                       Id::makeFromInt(static_cast<int64_t>((i + 1) % 1000)),
                       mixed, date, asDouble,
                       i % 2 == 0 ? Id::makeFromInt(value) : asDouble});
    }
    context._inputTable = table.asStaticView<0>();
    context._beginIndex = 0;
    context._endIndex = table.size();
    variableToColumnMap[Variable{"?int"}] = makeAlwaysDefinedColumn(0);
    variableToColumnMap[Variable{"?int2"}] = makeAlwaysDefinedColumn(1);
    variableToColumnMap[Variable{"?mixed"}] = makeAlwaysDefinedColumn(2);
    variableToColumnMap[Variable{"?date"}] = makeAlwaysDefinedColumn(3);
    variableToColumnMap[Variable{"?double"}] = makeAlwaysDefinedColumn(4);
    variableToColumnMap[Variable{"?numeric"}] = makeAlwaysDefinedColumn(5);
  }
};

SparqlExpression::Ptr variable(std::string name) {
  return std::make_unique<VariableExpression>(Variable{std::move(name)});
}

// Sort `ids` (in one column) with an `OrderBy` operation, and return the number
// of rows.
size_t orderBy(const std::vector<Id>& ids) {
  auto* qec = ad_utility::testing::getQec("");
  // The memory of the test context is limited, so drop the previous results.
  qec->getQueryTreeCache().clearAll();
  IdTable table{1, qec->getAllocator()};
  table.resize(ids.size());
  ql::ranges::copy(ids, table.getColumn(0).begin());
  auto subtree = ad_utility::makeExecutionTree<ValuesForTesting>(
      qec, std::move(table),
      std::vector<std::optional<Variable>>{Variable{"?x"}});
  OrderBy operation{qec, std::move(subtree), {{0, false}}};
  return operation.computeResultOnlyForTesting().idTableView().numRows();
}

}  // namespace

// Measure SPARQL expressions that read an `Id` for each row and pass it by
// value (filters, type checks, dates, and aggregates), and the sorting of
// `ORDER BY`. The input is a table in memory, so the times do not contain an
// index scan.
//
// NOTE: The work per row is small here, so the time depends a lot on how the
// compiler passes an `Id` to a function and returns it. An `Id` with the split
// layout has 16 bytes. The compiler can keep them in two registers, or write
// them to the stack and read them back for each row, which is much slower. The
// benchmark makes this difference visible for the real expressions, and shows
// whether a change of the `Id` also affects the default layout.
class SparqlExpressionIdBenchmark : public BenchmarkInterface {
 public:
  std::string name() const final {
    return "SPARQL expressions that pass Ids by value (filters, type checks, "
           "dates, and aggregates), and ORDER BY";
  }

  BenchmarkResults runAllBenchmarks() final {
    BenchmarkResults results{};
    ExpressionContext storage;
    auto add = [&results, &storage](const std::string& name,
                                    SparqlExpression::Ptr expression) {
      results.addMeasurement(name, [&storage, &expression] {
        size_t numResults = 0;
        for (size_t i = 0; i < repetitions; ++i) {
          auto result = expression->evaluate(&storage.context);
          numResults += result.index();
        }
        AD_LOG_INFO << "Result index " << numResults << std::endl;
      });
    };
    const std::string suffix = ", 1 million rows x 20";

    // Filters (Sparqloscope `filter-*`).
    add("?int < 500" + suffix,
        std::make_unique<LessThanExpression>(std::array{
            variable("?int"),
            SparqlExpression::Ptr{
                std::make_unique<IdExpression>(Id::makeFromInt(500))}}));
    add("?int = ?int2" + suffix, std::make_unique<EqualExpression>(std::array{
                                     variable("?int"), variable("?int2")}));

    // Type checks (Sparqloscope `number-of-*`).
    add("isLiteral(?mixed)" + suffix,
        makeIsLiteralExpression(variable("?mixed")));
    add("isBlank(?mixed)" + suffix, makeIsBlankExpression(variable("?mixed")));

    // Dates (Sparqloscope `date-*`).
    add("YEAR(?date)" + suffix, makeYearExpression(variable("?date")));

    // Aggregates over one implicit group (Sparqloscope `group-by-implicit-*`
    // and `distinct-count-*`).
    add("MIN(?int)" + suffix,
        std::make_unique<MinExpression>(false, variable("?int")));
    add("MIN(?double)" + suffix,
        std::make_unique<MinExpression>(false, variable("?double")));
    add("MIN(?numeric)" + suffix,
        std::make_unique<MinExpression>(false, variable("?numeric")));
    add("MIN(?date)" + suffix,
        std::make_unique<MinExpression>(false, variable("?date")));
    add("MAX(?int)" + suffix,
        std::make_unique<MaxExpression>(false, variable("?int")));
    add("SUM(?int)" + suffix,
        std::make_unique<SumExpression>(false, variable("?int")));
    add("COUNT(DISTINCT ?int)" + suffix,
        std::make_unique<CountExpression>(true, variable("?int")));

    // `ORDER BY` on random values of one datatype, and on integers and doubles
    // alternating.
    auto addOrderBy = [&results](const std::string& name, auto makeId) {
      std::mt19937_64 random{42};
      std::vector<Id> ids;
      ids.reserve(numRows);
      for (size_t i = 0; i < numRows; ++i) {
        ids.push_back(makeId(i, random() % 1'000'000'000));
      }
      results.addMeasurement(
          "ORDER BY " + name + ", 1 million rows x 3", [&ids] {
            size_t numResults = 0;
            for (size_t i = 0; i < 3; ++i) {
              numResults += orderBy(ids);
            }
            AD_LOG_INFO << "Rows " << numResults << std::endl;
          });
    };
    auto makeInt = [](size_t, uint64_t value) {
      return Id::makeFromInt(static_cast<int64_t>(value));
    };
    auto makeDouble = [](size_t, uint64_t value) {
      return Id::makeFromDouble(static_cast<double>(value) + 0.5);
    };
    addOrderBy("ints", makeInt);
    addOrderBy("doubles", makeDouble);
    addOrderBy("ints and doubles", [&](size_t i, uint64_t value) {
      return i % 2 == 0 ? makeInt(i, value) : makeDouble(i, value);
    });
    addOrderBy("vocab indices", [](size_t, uint64_t value) {
      return Id::makeFromVocabIndex(VocabIndex::make(value));
    });
    return results;
  }
};

AD_REGISTER_BENCHMARK(SparqlExpressionIdBenchmark);

}  // namespace ad_benchmark
