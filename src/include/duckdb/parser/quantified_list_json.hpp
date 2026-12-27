//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/quantified_list_json.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/serializer/serialization_data.hpp"
#include "duckdb/common/identifier.hpp"
#include <functional>

namespace duckdb {
class QueryNode;
class SelectNode;
class StarExpression;

//! The SQL JSON format can annotate a v2.0 ANY subquery with its original list syntax.
struct QuantifiedListJson : public SerializationData::CustomData {
	using Resolver = std::function<vector<Identifier>(const SelectNode &, const StarExpression &, bool)>;
	static void Prepare(QueryNode &query, const Resolver &resolve);
	static const char *GetType() {
		return "quantified_list_json";
	}
	static bool Enabled(const SerializationData &data) {
		return data.customs.find(GetType()) != data.customs.end();
	}
};

} // namespace duckdb
