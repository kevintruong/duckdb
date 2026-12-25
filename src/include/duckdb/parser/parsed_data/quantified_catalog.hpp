//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/parsed_data/quantified_catalog.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"

namespace duckdb {
class QueryNode;

//! Reconstruct the earlier view body for companion verification only.
void LowerSharedViewNames(QueryNode &query, bool output_names_used);
void LowerViewNamesWithoutSubqueryKeys(QueryNode &query, bool output_names_used);

template <class T>
unique_ptr<T> LowerCatalogDefinition(const T &definition, const SerializationOptions &options) {
	MemoryStream stream;
	BinarySerializer::Serialize(definition, stream, options);
	MemoryStream lowered(stream.GetData(), stream.GetPosition());
	return BinaryDeserializer::Deserialize<T>(lowered);
}

} // namespace duckdb
