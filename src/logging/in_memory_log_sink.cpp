#include "duckdb/logging/log_sink.hpp"

#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

namespace duckdb {

struct MemoryLogEntry {
	idx_t context_id;
	timestamp_t timestamp;
	LogLevel level;
	string type;
	string message;
};

struct MemoryLogBatch {
	vector<MemoryLogEntry> entries;
	vector<RegisteredLoggingContext> contexts;
};

struct MemoryLogDirectory {
	vector<shared_ptr<const MemoryLogBatch>> batches;
	idx_t entries = 0;
	idx_t contexts = 0;
};

struct InMemoryLogSinkScanState : public LogSinkScanState {
	explicit InMemoryLogSinkScanState(LoggingTargetTable table) : LogSinkScanState(table) {
	}
	shared_ptr<const MemoryLogDirectory> directory;
	idx_t batch = 0;
	idx_t offset = 0;
};

struct InMemoryLogStorage {
	mutex lock;
	shared_ptr<MemoryLogDirectory> directory = make_shared_ptr<MemoryLogDirectory>();
	MemoryLogBatch pending;
	unordered_set<idx_t> registered;
	idx_t buffer_limit = STANDARD_VECTOR_SIZE;
	bool only_full = false;

	bool CanAppend() const {
		return directory.use_count() == 1 && directory->batches.size() < directory->batches.capacity();
	}

	//! Prepare space before committing a flush. Pinning the old directory keeps its handles immutable while copying.
	template <class NEEDS_BATCH, class COMMIT>
	void Update(NEEDS_BATCH needs_batch, COMMIT commit) {
		shared_ptr<MemoryLogBatch> batch;
		for (;;) {
			shared_ptr<MemoryLogDirectory> previous, replacement;
			unique_lock<mutex> guard(lock);
			if (!needs_batch()) {
				commit(nullptr);
				return;
			}
			if (batch && CanAppend()) {
				commit(batch);
				return;
			}
			if (!CanAppend()) {
				previous = directory;
			}
			guard.unlock();
			if (!batch) {
				batch = make_shared_ptr<MemoryLogBatch>();
			}
			if (previous) {
				replacement = make_shared_ptr<MemoryLogDirectory>();
				replacement->batches.reserve(previous->batches.size() * 2 + 1);
				replacement->batches.insert(replacement->batches.end(), previous->batches.begin(),
				                            previous->batches.end());
				replacement->entries = previous->entries;
				replacement->contexts = previous->contexts;
			}
			guard.lock();
			if (!needs_batch()) {
				commit(nullptr);
				return;
			}
			if (previous && directory == previous) {
				directory = std::move(replacement);
			}
			if (CanAppend()) {
				commit(batch);
				return;
			}
			// guard is destroyed before the old directory and any unused replacement.
		}
	}

	void Publish(const shared_ptr<MemoryLogBatch> &batch) {
		directory->entries += batch->entries.size();
		directory->contexts += batch->contexts.size();
		directory->batches.push_back(batch);
	}

	void Flush(bool entries, bool contexts) {
		auto needs_batch = [&] {
			if (only_full) {
				return false;
			}
			if (!entries && !contexts) {
				throw InvalidConfigurationException("Cannot flush disabled logging target");
			}
			return (entries && !pending.entries.empty()) || (contexts && !pending.contexts.empty());
		};
		Update(needs_batch, [&](const shared_ptr<MemoryLogBatch> &batch) {
			if (!batch) {
				return;
			}
			if (entries) {
				batch->entries.swap(pending.entries);
			}
			if (contexts) {
				batch->contexts.swap(pending.contexts);
			}
			Publish(batch);
		});
	}

	template <class T>
	void ReserveOne(vector<T> &rows) const {
		if (rows.size() == rows.capacity()) {
			rows.reserve(MinValue<idx_t>(rows.size() * 2 + 1, MaxValue<idx_t>(buffer_limit, 1)));
		}
	}

	void Write(MemoryLogEntry entry, const RegisteredLoggingContext &context) {
		auto full = [&] {
			return pending.entries.size() + 1 >= buffer_limit;
		};
		auto new_context = [&] {
			return registered.find(context.context_id) == registered.end();
		};
		auto needs_batch = [&] {
			return full() || (new_context() && !pending.contexts.empty() && pending.contexts.size() >= buffer_limit);
		};
		Update(needs_batch, [&](const shared_ptr<MemoryLogBatch> &batch) {
			const bool flush_entries = full();
			const bool flush_old_contexts = batch && !flush_entries;
			vector<RegisteredLoggingContext> following;
			ReserveOne(pending.entries);
			if (new_context()) {
				if (flush_old_contexts) {
					following.push_back(context);
				} else {
					ReserveOne(pending.contexts);
				}
				registered.insert(context.context_id);
				if (flush_old_contexts) {
					batch->contexts.swap(pending.contexts);
					pending.contexts.swap(following);
				} else {
					pending.contexts.push_back(context);
				}
			}
			pending.entries.push_back(std::move(entry));
			if (batch) {
				if (flush_entries) {
					batch->entries.swap(pending.entries);
					batch->contexts.swap(pending.contexts);
				}
				Publish(batch);
			}
		});
	}

	void Reset(optional_idx limit, optional<bool> flush_only_full) {
		auto fresh = make_shared_ptr<MemoryLogDirectory>();
		MemoryLogBatch retired;
		unordered_set<idx_t> old_contexts;
		lock_guard<mutex> guard(lock);
		directory.swap(fresh);
		pending.entries.swap(retired.entries);
		pending.contexts.swap(retired.contexts);
		registered.swap(old_contexts);
		if (limit.IsValid()) {
			buffer_limit = limit.GetIndex();
		}
		if (flush_only_full) {
			only_full = *flush_only_full;
		}
	}
};

InMemoryLogSink::InMemoryLogSink(DatabaseInstance &) : storage(make_uniq<InMemoryLogStorage>()) {
}
InMemoryLogSink::~InMemoryLogSink() {
}

void InMemoryLogSink::WriteLogEntry(timestamp_t timestamp, LogLevel level, const string &type, const string &message,
                                    const RegisteredLoggingContext &context) {
	storage->Write({context.context_id, timestamp, level, type, message}, context);
}

void InMemoryLogSink::WriteLogEntries(DataChunk &, const RegisteredLoggingContext &) {
	throw NotImplementedException("Batched writes to the in-memory log sink are not implemented");
}

void InMemoryLogSink::FlushAll() {
	storage->Flush(true, true);
}

void InMemoryLogSink::Flush(LoggingTargetTable table) {
	storage->Flush(table == LoggingTargetTable::LOG_ENTRIES, table == LoggingTargetTable::LOG_CONTEXTS);
}

void InMemoryLogSink::Truncate() {
	storage->Reset(optional_idx(), nullopt);
}

void InMemoryLogSink::UpdateConfig(DatabaseInstance &, case_insensitive_map_t<Value> &config) {
	optional_idx limit;
	optional<bool> only_full;
	for (const auto &setting : config) {
		if (StringUtil::CIEquals(setting.first, "buffer_size")) {
			limit = setting.second.GetValue<uint64_t>();
		} else if (StringUtil::CIEquals(setting.first, "only_flush_on_full_buffer")) {
			only_full = setting.second.GetValue<bool>();
		} else if (StringUtil::CIEquals(setting.first, "normalize")) {
			throw InternalException("'normalize' setting should be handled in child class");
		} else {
			throw InvalidInputException("Unrecognized log sink config option for sink: '%s': '%s'", GetSinkName(),
			                            setting.first);
		}
	}
	if (limit.IsValid()) {
		storage->Reset(limit, only_full);
	} else if (only_full) {
		lock_guard<mutex> guard(storage->lock);
		storage->only_full = *only_full;
	}
}

bool InMemoryLogSink::IsEnabled(LoggingTargetTable table) {
	return table == LoggingTargetTable::LOG_ENTRIES || table == LoggingTargetTable::LOG_CONTEXTS;
}

bool InMemoryLogSink::CanScan(LoggingTargetTable table) {
	return IsEnabled(table);
}

unique_ptr<LogSinkScanState> InMemoryLogSink::CreateScanState(LoggingTargetTable table) const {
	if (table != LoggingTargetTable::LOG_ENTRIES && table != LoggingTargetTable::LOG_CONTEXTS) {
		throw InternalException("Invalid table for in-memory log scan");
	}
	return make_uniq<InMemoryLogSinkScanState>(table);
}

void InMemoryLogSink::InitializeScan(LogSinkScanState &state) const {
	auto &cursor = state.Cast<InMemoryLogSinkScanState>();
	shared_ptr<const MemoryLogDirectory> pin;
	{
		lock_guard<mutex> guard(storage->lock);
		pin = storage->directory;
	}
	cursor.directory = std::move(pin);
	cursor.row_count =
	    cursor.table == LoggingTargetTable::LOG_ENTRIES ? cursor.directory->entries : cursor.directory->contexts;
	cursor.batch = cursor.offset = 0;
}

optional_idx InMemoryLogSink::GetScanRowCount(LoggingTargetTable table) const {
	if (table != LoggingTargetTable::LOG_ENTRIES && table != LoggingTargetTable::LOG_CONTEXTS) {
		throw InternalException("Invalid table for in-memory log scan");
	}
	lock_guard<mutex> guard(storage->lock);
	return table == LoggingTargetTable::LOG_ENTRIES ? storage->directory->entries : storage->directory->contexts;
}

static void WriteEntries(DataChunk &out, idx_t out_offset, const vector<MemoryLogEntry> &entries, idx_t offset,
                         idx_t count) {
	auto ids = FlatVector::Writer<uint64_t>(out.data[0], count, out_offset);
	auto timestamps = FlatVector::Writer<timestamp_t>(out.data[1], count, out_offset);
	auto types = FlatVector::Writer<string_t>(out.data[2], count, out_offset);
	auto levels = FlatVector::Writer<string_t>(out.data[3], count, out_offset);
	auto messages = FlatVector::Writer<string_t>(out.data[4], count, out_offset);
	for (idx_t i = offset; i < offset + count; i++) {
		auto &entry = entries[i];
		ids.WriteValue(entry.context_id);
		timestamps.WriteValue(entry.timestamp);
		types.WriteValue(entry.type);
		levels.WriteValue(EnumUtil::ToString(entry.level));
		messages.WriteValue(entry.message);
	}
}

static void WriteOptional(VectorWriter<uint64_t> &writer, optional_idx value) {
	if (value.IsValid()) {
		writer.WriteValue(value.GetIndex());
	} else {
		writer.WriteNull();
	}
}

static void WriteContexts(DataChunk &out, idx_t out_offset, const vector<RegisteredLoggingContext> &contexts,
                          idx_t offset, idx_t count) {
	auto ids = FlatVector::Writer<uint64_t>(out.data[0], count, out_offset);
	auto scopes = FlatVector::Writer<string_t>(out.data[1], count, out_offset);
	auto connections = FlatVector::Writer<uint64_t>(out.data[2], count, out_offset);
	auto transactions = FlatVector::Writer<uint64_t>(out.data[3], count, out_offset);
	auto queries = FlatVector::Writer<uint64_t>(out.data[4], count, out_offset);
	auto threads = FlatVector::Writer<uint64_t>(out.data[5], count, out_offset);
	for (idx_t i = offset; i < offset + count; i++) {
		auto &record = contexts[i];
		ids.WriteValue(record.context_id);
		scopes.WriteValue(EnumUtil::ToString(record.context.scope));
		WriteOptional(connections, record.context.connection_id);
		WriteOptional(transactions, record.context.transaction_id);
		WriteOptional(queries, record.context.query_id);
		WriteOptional(threads, record.context.thread_id);
	}
}

bool InMemoryLogSink::Scan(LogSinkScanState &state, DataChunk &result) const {
	// Output allocation can spill and log back into this sink. Only read the pinned directory here.
	auto &cursor = state.Cast<InMemoryLogSinkScanState>();
	result.Reset();
	idx_t written = 0;
	while (written < STANDARD_VECTOR_SIZE && cursor.batch < cursor.directory->batches.size()) {
		auto &batch = *cursor.directory->batches[cursor.batch];
		const bool entries = state.table == LoggingTargetTable::LOG_ENTRIES;
		const auto size = entries ? batch.entries.size() : batch.contexts.size();
		auto offset = cursor.offset;
		auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE - written, size - offset);
		cursor.offset += count;
		if (cursor.offset == size) {
			++cursor.batch;
			cursor.offset = 0;
		}
		if (count) {
			if (entries) {
				WriteEntries(result, written, batch.entries, offset, count);
			} else {
				WriteContexts(result, written, batch.contexts, offset, count);
			}
			written += count;
		}
	}
	result.CheckCardinality(written);
	return written > 0;
}

} // namespace duckdb
