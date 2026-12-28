#include "catch.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/logging/log_sink.hpp"
#include "duckdb/main/database.hpp"

using namespace duckdb;

namespace {

constexpr auto ENTRIES = LoggingTargetTable::LOG_ENTRIES;
constexpr auto CONTEXTS = LoggingTargetTable::LOG_CONTEXTS;
using LogRows = vector<std::pair<uint64_t, string>>;

void WriteMessage(LogSink &sink, idx_t context_id, const string &message) {
	RegisteredLoggingContext context {context_id, LoggingContext(LogContextScope::CONNECTION)};
	context.context.connection_id = 100 + context_id;
	sink.WriteLogEntry(timestamp_t {}, LogLevel::LOG_INFO, "snapshot", message, context);
}

unique_ptr<LogSinkScanState> OpenScan(LogSink &sink, LoggingTargetTable table) {
	auto state = sink.CreateScanState(table);
	sink.InitializeScan(*state);
	return state;
}

LogRows ReadRemaining(LogSink &sink, LogSinkScanState &state) {
	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), LogSink::GetSchema(state.table));
	LogRows rows;
	while (sink.Scan(state, chunk)) {
		for (idx_t i = 0; i < chunk.size(); ++i) {
			auto context_id = chunk.GetValue(0, i).GetValue<uint64_t>();
			auto value = chunk.GetValue(state.table == ENTRIES ? 4 : 2, i).ToString();
			rows.emplace_back(context_id, value);
		}
	}
	return rows;
}

} // namespace

TEST_CASE("Memory log scans pin entry and context rows across publication", "[logging]") {
	DuckDB db(nullptr);
	auto sink = db.instance->GetLogManager().GetLogSink();
	sink->Truncate();

	WriteMessage(*sink, 7, "first");
	WriteMessage(*sink, 9, "second");
	sink->FlushAll();
	auto entries = OpenScan(*sink, ENTRIES);
	auto contexts = OpenScan(*sink, CONTEXTS);

	LogRows expected_entries {{7, "first"}, {9, "second"}};
	LogRows expected_contexts {{7, "107"}, {9, "109"}};
	SECTION("append") {
		WriteMessage(*sink, 5, "later");
		sink->FlushAll();
		CHECK(ReadRemaining(*sink, *entries) == expected_entries);
		CHECK(ReadRemaining(*sink, *contexts) == expected_contexts);
		expected_entries.emplace_back(5, "later");
		expected_contexts.emplace_back(5, "105");
	}
	SECTION("truncate then publish equal numbers of rows") {
		sink->Truncate();
		WriteMessage(*sink, 9, "first");
		WriteMessage(*sink, 7, "second");
		sink->FlushAll();
		CHECK(ReadRemaining(*sink, *entries) == expected_entries);
		CHECK(ReadRemaining(*sink, *contexts) == expected_contexts);
		expected_entries = {{9, "first"}, {7, "second"}};
		expected_contexts = {{9, "109"}, {7, "107"}};
	}
	auto fresh_entries = OpenScan(*sink, ENTRIES);
	auto fresh_contexts = OpenScan(*sink, CONTEXTS);
	CHECK(ReadRemaining(*sink, *fresh_entries) == expected_entries);
	CHECK(ReadRemaining(*sink, *fresh_contexts) == expected_contexts);
}

TEST_CASE("Memory log scan keeps its partial final chunk after truncate", "[logging]") {
	DuckDB db(nullptr);
	auto sink = db.instance->GetLogManager().GetLogSink();
	sink->Truncate();
	for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; ++i) {
		WriteMessage(*sink, 7, "full chunk");
	}
	WriteMessage(*sink, 9, "tail");
	sink->FlushAll();
	auto scan = OpenScan(*sink, ENTRIES);
	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), LogSink::GetSchema(ENTRIES));
	REQUIRE(sink->Scan(*scan, chunk));
	REQUIRE(chunk.size() == STANDARD_VECTOR_SIZE);

	sink->Truncate();
	const LogRows expected {{9, "tail"}};
	CHECK(ReadRemaining(*sink, *scan) == expected);
	auto fresh = OpenScan(*sink, ENTRIES);
	CHECK(ReadRemaining(*sink, *fresh).empty());
}

namespace {

struct LoggingAllocation : PrivateAllocatorData {
	optional_ptr<LogSink> sink;

	static data_ptr_t Allocate(PrivateAllocatorData *data, idx_t size) {
		auto &state = data->Cast<LoggingAllocation>();
		if (state.sink) {
			auto &sink = *state.sink;
			state.sink = nullptr;
			// A spill while allocating scan output can log a filesystem write on this thread.
			WriteMessage(sink, 9, "spill");
			sink.FlushAll();
		}
		return Allocator::DefaultAllocate(data, size);
	}
};

} // namespace

TEST_CASE("Memory log scans allow logging during output allocation", "[logging]") {
	DuckDB db(nullptr);
	auto sink = db.instance->GetLogManager().GetLogSink();
	sink->Truncate();
	const string message(4096, 'x');
	WriteMessage(*sink, 7, message);
	sink->FlushAll();
	auto scan = OpenScan(*sink, ENTRIES);

	Allocator allocator(LoggingAllocation::Allocate, Allocator::DefaultFree, Allocator::DefaultReallocate,
	                    make_uniq<LoggingAllocation>());
	DataChunk chunk;
	chunk.Initialize(allocator, LogSink::GetSchema(ENTRIES));
	auto &state = allocator.GetPrivateData()->Cast<LoggingAllocation>();
	state.sink = *sink;
	REQUIRE(sink->Scan(*scan, chunk));
	REQUIRE_FALSE(state.sink);
	REQUIRE(chunk.size() == 1);
	CHECK(chunk.GetValue(4, 0).ToString() == message);
	CHECK_FALSE(sink->Scan(*scan, chunk));

	auto fresh = OpenScan(*sink, ENTRIES);
	const LogRows expected {{7, message}, {9, "spill"}};
	CHECK(ReadRemaining(*sink, *fresh) == expected);
}

TEST_CASE("Memory log full-buffer mode ignores manual flushes", "[logging]") {
	DuckDB db(nullptr);
	auto sink = db.instance->GetLogManager().GetLogSink();
	case_insensitive_map_t<Value> config {{"buffer_size", Value::UBIGINT(2)},
	                                      {"only_flush_on_full_buffer", Value(true)}};
	sink->UpdateConfig(*db.instance, config);
	WriteMessage(*sink, 7, "first");
	sink->FlushAll();
	sink->Flush(ENTRIES);
	sink->Flush(CONTEXTS);
	sink->Flush(LoggingTargetTable::ALL_LOGS);
	CHECK(sink->GetScanRowCount(ENTRIES).GetIndex() == 0);
	CHECK(sink->GetScanRowCount(CONTEXTS).GetIndex() == 0);

	WriteMessage(*sink, 7, "second");
	CHECK(sink->GetScanRowCount(ENTRIES).GetIndex() == 2);
	CHECK(sink->GetScanRowCount(CONTEXTS).GetIndex() == 1);
	config = {{"only_flush_on_full_buffer", Value(false)}};
	sink->UpdateConfig(*db.instance, config);
	REQUIRE_THROWS_WITH(sink->Flush(LoggingTargetTable::ALL_LOGS), Catch::Contains("disabled logging target"));
}
