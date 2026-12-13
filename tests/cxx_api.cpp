// Purpose: reads candledb.h as the C++23 applications that link libcandledb do - C linkage, nothing C alone accepts,
// clean at /W4 /permissive- and -Wall -Wextra - and makes the round trip they make: a batch of bars and an ingest
// cursor committed together, then point, as-of and seq reads, a bulk scan, the polling helpers and a verify through
// a read-only handle, and the magic an application reads to tell a database file from an older format.
// SPDX-License-Identifier: MIT

#include "candledb.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string_view>
#include <system_error>

namespace
{
	struct bar
	{
		double open;
		double high;
		double low;
		double close;
		uint64_t volume;
	};

	struct close_db
	{
		void operator()(CandleDB* db) const { candledb_close(db); }
	};

	struct destroy_batch
	{
		void operator()(CandleDB_Batch* batch) const { candledb_batch_destroy(batch); }
	};

	struct close_iter
	{
		void operator()(CandleDB_Iter* it) const { candledb_iter_close(it); }
	};

	struct free_value
	{
		void operator()(void* value) const { candledb_free(value); }
	};

	using db_ptr = std::unique_ptr<CandleDB, close_db>;
	using value_ptr = std::unique_ptr<void, free_value>;

	constexpr auto db_path = "tmp/cxx_api.dat";
	constexpr uint64_t btc = 1;
	constexpr uint64_t eth = 2;
	constexpr uint64_t minute = 60'000'000'000ull;
	constexpr std::string_view cursor = "offset=120";

	int checks = 0;
	int failures = 0;

	void check(bool ok, std::string_view what)
	{
		++checks;
		if (!ok) ++failures;
		std::printf("  %-48.*s%s\n", static_cast<int>(what.size()), what.data(), ok ? "PASS" : "FAIL");
	}

	db_ptr open_db(uint32_t flags)
	{
		CandleDB* db = nullptr;
		if (candledb_open(&db, db_path, 64, flags) != CANDLEDB_OK) return nullptr;
		return db_ptr(db);
	}

	// The store hands back the bytes it was given, so a value is compared as bytes.
	bool same_bar(const void* value, size_t len, const bar& expected)
	{
		const auto want = std::as_bytes(std::span(&expected, 1));
		return len == want.size() && std::ranges::equal(std::span(static_cast<const std::byte*>(value), len), want);
	}

	void write_bars(std::span<const bar> bars)
	{
		const auto db = open_db(0);
		check(db != nullptr, "open creates the file");
		if (!db) return;

		const std::unique_ptr<CandleDB_Batch, destroy_batch> batch(candledb_batch_create());
		bool queued = batch != nullptr;
		// Newest first: the engine sorts a batch before it applies it.
		for (size_t i = bars.size(); queued && i-- > 0;)
			queued = candledb_batch_put(batch.get(), btc, i * minute, &bars[i], sizeof(bar)) == CANDLEDB_OK;
		// Two fills under one timestamp, told apart by seq.
		queued = queued &&
		         candledb_batch_put_seq(batch.get(), eth, 5 * minute, 1, &bars[1], sizeof(bar)) == CANDLEDB_OK;
		queued = queued &&
		         candledb_batch_put_seq(batch.get(), eth, 5 * minute, 0, &bars[0], sizeof(bar)) == CANDLEDB_OK;
		queued = queued && candledb_batch_put_meta(batch.get(), "cursor", cursor.data(), cursor.size()) == CANDLEDB_OK;
		check(queued && candledb_batch_count(batch.get()) == bars.size() + 2, "batch queues bars and a cursor");
		check(queued && candledb_write(db.get(), batch.get()) == CANDLEDB_OK, "write commits the batch");
	}

	void read_bars(std::span<const bar> bars)
	{
		const auto db = open_db(CANDLEDB_OPEN_READONLY);
		check(db != nullptr, "open read-only");
		if (!db) return;

		void* raw = nullptr;
		size_t len = 0;
		CandleDB_Status status = candledb_get(db.get(), btc, 7 * minute, &raw, &len);
		value_ptr value(raw);
		check(status == CANDLEDB_OK && same_bar(value.get(), len, bars[7]), "get returns the bar written");

		uint64_t time = 0;
		uint32_t seq = 0;
		raw = nullptr;
		status = candledb_get_le(db.get(), btc, 7 * minute + minute / 2, &time, &seq, &raw, &len);
		value.reset(raw);
		check(status == CANDLEDB_OK && time == 7 * minute && seq == 0 && same_bar(value.get(), len, bars[7]),
		      "get_le finds the bar as of a later time");

		raw = nullptr;
		status = candledb_get_seq(db.get(), eth, 5 * minute, 1, &raw, &len);
		value.reset(raw);
		check(status == CANDLEDB_OK && same_bar(value.get(), len, bars[1]), "get_seq tells fills apart");

		std::array<CandleDB_Rec, 16> records{};
		size_t scanned = 0;
		bool in_order = true;
		const std::unique_ptr<CandleDB_Iter, close_iter> it(candledb_scan(db.get(), btc, 10 * minute, 59 * minute));
		while (it)
		{
			const size_t got = candledb_iter_next_batch(it.get(), records.data(), records.size());
			if (got == 0) break;
			for (const auto& record : std::span(records).first(got))
			{
				const size_t index = 10 + scanned++;
				in_order = in_order && record.symbol == btc && record.time == index * minute && index < bars.size() &&
				           same_bar(record.value, record.len, bars[index]);
			}
		}
		check(it && candledb_iter_status(it.get()) == CANDLEDB_OK && scanned == 50 && in_order,
		      "scan yields the range in time order");

		uint64_t first = 1;
		uint64_t last = 0;
		uint64_t count = 0;
		check(candledb_min_time(db.get(), btc, &first) == CANDLEDB_OK && first == 0 &&
		          candledb_max_time(db.get(), btc, &last) == CANDLEDB_OK && last == (bars.size() - 1) * minute &&
		          candledb_count(db.get(), btc, &count) == CANDLEDB_OK && count == bars.size(),
		      "min_time, max_time and count");

		CandleDB_SymbolInfo info{};
		check(candledb_symbol_info(db.get(), eth, &info) == CANDLEDB_OK && info.record_count == 2 &&
		          info.min_time == 5 * minute && info.max_time == 5 * minute,
		      "symbol_info counts both fills");

		raw = nullptr;
		status = candledb_get_meta(db.get(), "cursor", &raw, &len);
		value.reset(raw);
		check(status == CANDLEDB_OK && std::string_view(static_cast<const char*>(value.get()), len) == cursor,
		      "the cursor commits with the data");

		CandleDB_VerifyReport report{};
		check(candledb_verify(db.get(), &report) == CANDLEDB_OK && report.symbols == 2 &&
		          report.records == bars.size() + 2 && report.errors == 0,
		      "verify finds the file sound");
	}
}

int main()
{
	std::printf("libcandledb from C++23\n================\n\n");

	std::error_code ignored;
	std::filesystem::create_directories("tmp", ignored);
	std::filesystem::remove(db_path, ignored);

	std::array<bar, 120> bars{};
	for (size_t i = 0; i < bars.size(); ++i)
	{
		const double price = 100.0 + static_cast<double>(i);
		bars[i] = {price, price + 2.0, price - 2.0, price + 1.0, 1000 + i};
	}

	write_bars(bars);
	read_bars(bars);

	// Applications read the first eight bytes of a file to tell a database of this format from an older one.
	uint64_t magic = 0;
	std::ifstream file(db_path, std::ios::binary);
	file.read(reinterpret_cast<char*>(&magic), sizeof(magic));
	check(file && magic == CANDLEDB_MAGIC && candledb_format_version() == (CANDLEDB_MAGIC & 0xFFu),
	      "the file begins with CANDLEDB_MAGIC");
	file.close();

	check(std::string_view(candledb_strerror(CANDLEDB_NOT_FOUND)) == "not found", "strerror names a status");

	std::filesystem::remove(db_path, ignored);
	std::printf("\n================\nResults: %d/%d passed, %d failed\n", checks - failures, checks, failures);
	return failures == 0 ? 0 : 1;
}
