#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/storage/buffer_manager.hpp"

namespace duckdb {

//! Counts ordinary heap memory towards DuckDB's memory limit for as long as it lives. Reserving makes room by
//! evicting DuckDB's own pages first and then every graph structure that no query is reading.
class GqlMemoryReservation {
public:
	GqlMemoryReservation() = default;
	~GqlMemoryReservation() {
		Release();
	}
	GqlMemoryReservation(GqlMemoryReservation &&other) noexcept {
		std::swap(manager, other.manager);
		std::swap(bytes, other.bytes);
	}
	GqlMemoryReservation &operator=(GqlMemoryReservation &&other) noexcept {
		std::swap(manager, other.manager);
		std::swap(bytes, other.bytes);
		return *this;
	}
	GqlMemoryReservation(const GqlMemoryReservation &) = delete;
	GqlMemoryReservation &operator=(const GqlMemoryReservation &) = delete;

	//! Adds to the reservation, or leaves it as it was and returns false when the memory limit has no room.
	bool TryGrow(ClientContext &context, idx_t more);
	//! Adds to the reservation, or throws an OutOfMemoryException that names what the memory was for.
	void Grow(ClientContext &context, idx_t more, const string &purpose);
	//! Adds `each` bytes for as many of `workers` as there is room for, but at least one, and returns how many.
	idx_t GrowPerWorker(ClientContext &context, idx_t workers, idx_t each, const string &purpose);
	void Shrink(idx_t less);
	void Release() {
		Shrink(bytes);
	}
	idx_t Bytes() const {
		return bytes;
	}

private:
	optional_ptr<BufferManager> manager;
	idx_t bytes = 0;
};

} // namespace duckdb
