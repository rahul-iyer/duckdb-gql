#pragma once

#include "duckdb/common/atomic.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

namespace duckdb {

//! How many workers GqlParallelFor uses for so many items.
inline idx_t GqlParallelWorkers(ClientContext &context, idx_t count, idx_t grain) {
	const auto threads = NumericCast<idx_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	return MaxValue<idx_t>(1, MinValue<idx_t>(threads, (count + grain - 1) / MaxValue<idx_t>(1, grain)));
}

//! Calls work(worker, begin, end) over [0, count) in chunks of `grain` on DuckDB's threads. A worker's calls
//! never overlap, so it can index state of its own. Stops early, and throws, once the query is interrupted. At
//! most `max_workers` run, for when there is not the memory for more.
template <class WORK>
void GqlParallelFor(ClientContext &context, idx_t count, idx_t grain, const WORK &work,
                    idx_t max_workers = NumericLimits<idx_t>::Maximum()) {
	grain = MaxValue<idx_t>(1, grain);
	atomic<idx_t> next(0);
	auto run = [&](idx_t worker) {
		while (true) {
			const auto begin = next.fetch_add(grain);
			if (begin >= count) {
				return;
			}
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			work(worker, begin, MinValue<idx_t>(count, begin + grain));
		}
	};
	const auto workers = MinValue(max_workers, GqlParallelWorkers(context, count, grain));
	if (workers <= 1) {
		run(0);
		return;
	}
	using RUN = decltype(run);
	struct Worker : BaseExecutorTask {
		Worker(TaskExecutor &executor, const RUN &run_p, idx_t index_p)
		    : BaseExecutorTask(executor), run(run_p), index(index_p) {
		}
		void ExecuteTask() override {
			run(index);
		}
		const RUN &run;
		idx_t index;
	};
	TaskExecutor executor(context);
	for (idx_t worker = 0; worker < workers; worker++) {
		executor.ScheduleTask(make_uniq<Worker>(executor, run, worker));
	}
	executor.WorkOnTasks();
}

//! Splits the vertices of a CSR into ranges with about as many edges each, and calls work(first, last) for
//! every range in parallel. `rows` is how much each call reads whatever its range, which bounds their number.
template <class OFFSETS, class WORK>
void GqlParallelRanges(ClientContext &context, const OFFSETS &offsets, idx_t rows, const WORK &work) {
	const auto vertices = offsets.size() - 1;
	const auto ranges = MinValue(GqlParallelWorkers(context, rows, idx_t(1) << 14), MaxValue<idx_t>(1, vertices));
	const auto edges = static_cast<idx_t>(offsets[vertices]);
	vector<idx_t> bounds(ranges + 1, vertices);
	bounds[0] = 0;
	for (idx_t range = 1; range < ranges; range++) {
		const auto wanted = edges / ranges * range;
		idx_t low = bounds[range - 1], high = vertices;
		while (low < high) {
			const auto middle = low + (high - low) / 2;
			if (static_cast<idx_t>(offsets[middle]) < wanted) {
				low = middle + 1;
			} else {
				high = middle;
			}
		}
		bounds[range] = low;
	}
	GqlParallelFor(context, ranges, 1, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t range = begin; range < end; range++) {
			if (bounds[range] < bounds[range + 1]) {
				work(bounds[range], bounds[range + 1]);
			}
		}
	});
}

} // namespace duckdb
