#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>

#include "AllocationTracker.h"
#include "Log.h"

namespace FlashCpp {

struct ManglingTelemetrySnapshot {
	uint64_t calls = 0;
	uint64_t duration_us = 0;
	uint64_t allocations = 0;
	uint64_t allocated_bytes = 0;
	bool allocation_tracking = false;
};

struct ManglingTelemetryStats {
	std::atomic<uint64_t> calls{0};
	std::atomic<uint64_t> duration_us{0};
	std::atomic<uint64_t> allocations{0};
	std::atomic<uint64_t> allocated_bytes{0};
	std::atomic<uint8_t> allocation_tracking{0};
};

inline ManglingTelemetryStats& manglingTelemetryStats() {
	static ManglingTelemetryStats stats;
	return stats;
}

inline thread_local uint32_t g_mangling_telemetry_depth = 0;

// Counts only the outermost mangling entry point of each nested chain, so a
// caller and the helpers it invokes never contribute the same work twice.
class ManglingTelemetryScope {
public:
	ManglingTelemetryScope() {
		if (g_mangling_telemetry_depth != 0) {
			return;
		}
		++g_mangling_telemetry_depth;
		outermost_ = true;
		start_ = std::chrono::high_resolution_clock::now();
		if (FlashCpp::AllocationTracker::isEnabled()) {
			const FlashCpp::AllocationTracker::Snapshot before = FlashCpp::AllocationTracker::snapshot();
			allocations_before_ = before.allocation_count;
			bytes_before_ = before.bytes_allocated;
			track_allocations_ = true;
		}
	}

	~ManglingTelemetryScope() {
		if (!outermost_) {
			return;
		}
		const auto end = std::chrono::high_resolution_clock::now();
		const uint64_t elapsed_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - start_).count());
		ManglingTelemetryStats& stats = manglingTelemetryStats();
		stats.calls.fetch_add(1, std::memory_order_relaxed);
		stats.duration_us.fetch_add(elapsed_us, std::memory_order_relaxed);
		if (track_allocations_) {
			const FlashCpp::AllocationTracker::Snapshot after = FlashCpp::AllocationTracker::snapshot();
			stats.allocations.fetch_add(after.allocation_count > allocations_before_ ? after.allocation_count - allocations_before_ : 0,
				std::memory_order_relaxed);
			stats.allocated_bytes.fetch_add(after.bytes_allocated > bytes_before_ ? after.bytes_allocated - bytes_before_ : 0,
				std::memory_order_relaxed);
			stats.allocation_tracking.store(1, std::memory_order_relaxed);
		}
		--g_mangling_telemetry_depth;
	}

	ManglingTelemetryScope(const ManglingTelemetryScope&) = delete;
	ManglingTelemetryScope& operator=(const ManglingTelemetryScope&) = delete;
	ManglingTelemetryScope(ManglingTelemetryScope&&) = delete;
	ManglingTelemetryScope& operator=(ManglingTelemetryScope&&) = delete;

private:
	std::chrono::high_resolution_clock::time_point start_{};
	uint64_t allocations_before_ = 0;
	uint64_t bytes_before_ = 0;
	bool outermost_ = false;
	bool track_allocations_ = false;
};

inline ManglingTelemetrySnapshot manglingTelemetrySnapshot() {
	const ManglingTelemetryStats& stats = manglingTelemetryStats();
	ManglingTelemetrySnapshot snapshot;
	snapshot.calls = stats.calls.load(std::memory_order_relaxed);
	snapshot.duration_us = stats.duration_us.load(std::memory_order_relaxed);
	snapshot.allocations = stats.allocations.load(std::memory_order_relaxed);
	snapshot.allocated_bytes = stats.allocated_bytes.load(std::memory_order_relaxed);
	snapshot.allocation_tracking = stats.allocation_tracking.load(std::memory_order_relaxed) != 0;
	return snapshot;
}

inline void resetManglingTelemetry() {
	ManglingTelemetryStats& stats = manglingTelemetryStats();
	stats.calls.store(0, std::memory_order_relaxed);
	stats.duration_us.store(0, std::memory_order_relaxed);
	stats.allocations.store(0, std::memory_order_relaxed);
	stats.allocated_bytes.store(0, std::memory_order_relaxed);
	stats.allocation_tracking.store(0, std::memory_order_relaxed);
}

// Aggregate subset of the existing phase rows: mangling stays inside those
// phases, so this row is deliberately excluded from tracked_time.
inline void printManglingTelemetry() {
	const ManglingTelemetrySnapshot snapshot = manglingTelemetrySnapshot();
	if (snapshot.calls == 0) {
		return;
	}
	const double ms = static_cast<double>(snapshot.duration_us) / 1000.0;
	if (snapshot.allocation_tracking) {
		FLASH_LOG(General, Info, "Name Mangling (subset of above) | ", std::fixed, std::setprecision(3), std::setw(10), ms, " ms | calls=", snapshot.calls,
				  " | allocs=", snapshot.allocations, " (", snapshot.allocated_bytes, " bytes)");
	} else {
		FLASH_LOG(General, Info, "Name Mangling (subset of above) | ", std::fixed, std::setprecision(3), std::setw(10), ms, " ms | calls=", snapshot.calls,
				  " | allocs=n/a (pass --alloc-stats)");
	}
}

} // namespace FlashCpp
