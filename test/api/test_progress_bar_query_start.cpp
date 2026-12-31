#ifndef DUCKDB_NO_THREADS

#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/progress_bar/display/terminal_progress_bar_display.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <thread>

using namespace duckdb;

// A display that records the times it shows, and its own elapsed time when the query finished, instead of printing
class RecordingDisplay : public TerminalProgressBarDisplay {
public:
	void PrintProgressInternal(int32_t percentage, double seconds, bool is_finished) override {
		if (is_finished) {
			finished_seconds = seconds;
			bar_seconds = GetElapsedDuration();
		} else {
			remaining_seconds = seconds;
		}
	}

	std::atomic<double> finished_seconds {-1};
	std::atomic<double> bar_seconds {-1};
	std::atomic<double> remaining_seconds {-1};
};

static unique_ptr<FunctionData> SlowBind(BindScalarFunctionInput &input) {
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	return nullptr;
}

static void SlowBindExecute(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(args.data[0]);
}

TEST_CASE("The finished progress bar shows the time since the query started including its binding", "[progress-bar]") {
	SECTION("the display shows the query start once finished, and estimates with its own time") {
		RecordingDisplay display;
		display.SetQueryStart(std::chrono::steady_clock::now() - std::chrono::seconds(10));
		display.Update(50);
		REQUIRE(display.remaining_seconds < 5);
		display.Finish();
		REQUIRE(display.finished_seconds >= 10);
	}
	SECTION("without a query start, the display shows its own time") {
		RecordingDisplay display;
		display.Finish();
		REQUIRE(display.finished_seconds >= 0);
		REQUIRE(display.finished_seconds < 5);
	}
	SECTION("a query passes its start to the display") {
		DuckDB db(nullptr);
		Connection con(db);
		ScalarFunction slow_bind("slow_bind", {LogicalType::BIGINT}, LogicalType::BIGINT, SlowBindExecute, SlowBind);
		CreateScalarFunctionInfo info(slow_bind);
		con.context->RunFunctionInTransaction(
		    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });

		REQUIRE_NO_FAIL(con.Query("PRAGMA enable_progress_bar"));
		REQUIRE_NO_FAIL(con.Query("PRAGMA enable_print_progress_bar"));
		REQUIRE_NO_FAIL(con.Query("PRAGMA progress_bar_time=0"));
		// the display is destroyed with the query, so it copies its times out
		double finished_seconds = -1;
		double bar_seconds = -1;
		ClientConfig::GetConfig(*con.context).display_create_func = [&]() -> unique_ptr<ProgressBarDisplay> {
			class CopyingDisplay : public RecordingDisplay {
			public:
				CopyingDisplay(double &finished_p, double &bar_p) : finished(finished_p), bar(bar_p) {
				}
				~CopyingDisplay() override {
					finished = finished_seconds;
					bar = bar_seconds;
				}
				double &finished;
				double &bar;
			};
			return make_uniq<CopyingDisplay>(finished_seconds, bar_seconds);
		};
		REQUIRE_NO_FAIL(con.Query("SELECT count(slow_bind(range)) FROM range(10000000)"));
		REQUIRE(bar_seconds >= 0);
		REQUIRE(finished_seconds - bar_seconds >= 0.5);
		ClientConfig::GetConfig(*con.context).display_create_func = nullptr;
	}
}

#endif
