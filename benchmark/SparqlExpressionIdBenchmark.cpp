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
#include "../test/util/IdTestHelpers.h"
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
using namespace ad_utility::testing;
using sparqlExpression::detail::CountExpression;
using sparqlExpression::detail::MaxExpression;
using sparqlExpression::detail::MinExpression;
using sparqlExpression::detail::SumExpression;

constexpr size_t numRows = 1'000'000;
constexpr size_t repetitions = 20;

// The row `i` of the table in `ExpressionContext`, with the columns `?int`
// (integers from 1000 distinct values), `?int2` (the same shifted by one row),
// `?mixed` (integers and blank nodes alternating), `?date` (dates from 200
// years), `?double` (doubles from 1000 distinct values), and `?numeric`
// (integers and doubles alternating).
std::array<Id, 6> makeRow(size_t i) {
  auto value = static_cast<int64_t>(i % 1000);
  bool isEven = i % 2 == 0;
  Id asInt = IntId(value);
  Id nextInt = IntId((i + 1) % 1000);
  Id blankNode = BlankNodeId(i);
  Id date = Id::makeFromDate(
      DateYearOrDuration{Date{static_cast<int>(1900 + value % 200), 1, 1}});
  Id asDouble = DoubleId(static_cast<double>(value) + 0.5);
  return {asInt, nextInt,  isEven ? asInt : blankNode,
          date,  asDouble, isEven ? asInt : asDouble};
}

// The context to evaluate an expression on a table with `numRows` rows, see
// `makeRow` for the columns.
struct ExpressionContext {
  QueryExecutionContext* qec = getQec("");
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
      table.push_back(makeRow(i));
    }
    context._inputTable = table.asStaticView<0>();
    context._beginIndex = 0;
    context._endIndex = table.size();
    ColumnIndex column = 0;
    for (const char* name :
         {"?int", "?int2", "?mixed", "?date", "?double", "?numeric"}) {
      variableToColumnMap[Variable{name}] = makeAlwaysDefinedColumn(column);
      ++column;
    }
  }
};

// Short helpers to create the expressions below.
SparqlExpression::Ptr variable(std::string name) {
  return std::make_unique<VariableExpression>(Variable{std::move(name)});
}

SparqlExpression::Ptr constant(Id id) {
  return std::make_unique<IdExpression>(id);
}

template <typename Expression>
SparqlExpression::Ptr compare(SparqlExpression::Ptr left,
                              SparqlExpression::Ptr right) {
  return std::make_unique<Expression>(
      std::array{std::move(left), std::move(right)});
}

template <typename Expression>
SparqlExpression::Ptr aggregate(std::string name, bool distinct = false) {
  return std::make_unique<Expression>(distinct, variable(std::move(name)));
}

// Create `numRows` `Id`s, where `makeId` gets the row and a random value.
template <typename MakeId>
std::vector<Id> makeRandomIds(MakeId makeId) {
  std::mt19937_64 random{42};
  std::vector<Id> ids;
  ids.reserve(numRows);
  for (size_t i = 0; i < numRows; ++i) {
    ids.push_back(makeId(i, random() % 1'000'000'000));
  }
  return ids;
}

// Sort `ids` (in one column) with an `OrderBy` operation, and return the number
// of rows.
size_t orderBy(const std::vector<Id>& ids) {
  auto* qec = getQec("");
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
// value (filters, type checks, dates, arithmetic, and aggregates), and the
// sorting of `ORDER BY`. The input is a table in memory, so the times do not
// contain an index scan.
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
           "dates, arithmetic, and aggregates), and ORDER BY";
  }

  BenchmarkResults runAllBenchmarks() final {
    BenchmarkResults results{};
    ExpressionContext storage;
    measureExpressions(results, storage);
    measureOrderBy(results);
    return results;
  }

 private:
  static void measureExpressions(BenchmarkResults& results,
                                 ExpressionContext& storage) {
    auto add = [&results, &storage](const std::string& name,
                                    SparqlExpression::Ptr expression) {
      results.addMeasurement(
          name + ", 1 million rows x 20", [&storage, &expression] {
            size_t numResults = 0;
            for (size_t i = 0; i < repetitions; ++i) {
              auto result = expression->evaluate(&storage.context);
              numResults += result.index();
            }
            AD_LOG_INFO << "Result index " << numResults << std::endl;
          });
    };

    // Filters (Sparqloscope `filter-*`).
    add("?int < 500",
        compare<LessThanExpression>(variable("?int"), constant(IntId(500))));
    add("?int = ?int2",
        compare<EqualExpression>(variable("?int"), variable("?int2")));

    // Type checks (Sparqloscope `number-of-*`).
    add("isLiteral(?mixed)", makeIsLiteralExpression(variable("?mixed")));
    add("isBlank(?mixed)", makeIsBlankExpression(variable("?mixed")));

    // Dates (Sparqloscope `date-*`).
    add("YEAR(?date)", makeYearExpression(variable("?date")));

    // Arithmetic, which creates a new `Id` for each row.
    add("?int + ?int2", makeAddExpression(variable("?int"), variable("?int2")));

    // Aggregates over one implicit group (Sparqloscope `group-by-implicit-*`
    // and `distinct-count-*`).
    add("MIN(?int)", aggregate<MinExpression>("?int"));
    add("MIN(?double)", aggregate<MinExpression>("?double"));
    add("MIN(?numeric)", aggregate<MinExpression>("?numeric"));
    add("MIN(?date)", aggregate<MinExpression>("?date"));
    add("MAX(?int)", aggregate<MaxExpression>("?int"));
    add("SUM(?int)", aggregate<SumExpression>("?int"));
    add("COUNT(DISTINCT ?int)", aggregate<CountExpression>("?int", true));
  }

  // `ORDER BY` on random values of one datatype, and on integers and doubles
  // alternating.
  static void measureOrderBy(BenchmarkResults& results) {
    auto add = [&results](const std::string& name, auto makeId) {
      std::vector<Id> ids = makeRandomIds(makeId);
      results.addMeasurement(
          "ORDER BY " + name + ", 1 million rows x 3", [&ids] {
            size_t numResults = 0;
            for (size_t i = 0; i < 3; ++i) {
              numResults += orderBy(ids);
            }
            AD_LOG_INFO << "Rows " << numResults << std::endl;
          });
    };
    auto makeInt = [](size_t, uint64_t value) { return IntId(value); };
    auto makeDouble = [](size_t, uint64_t value) {
      return DoubleId(static_cast<double>(value) + 0.5);
    };
    add("ints", makeInt);
    add("doubles", makeDouble);
    add("ints and doubles", [&](size_t i, uint64_t value) {
      return i % 2 == 0 ? makeInt(i, value) : makeDouble(i, value);
    });
    add("vocab indices", [](size_t, uint64_t value) { return VocabId(value); });
  }
};

AD_REGISTER_BENCHMARK(SparqlExpressionIdBenchmark);

}  // namespace ad_benchmark
