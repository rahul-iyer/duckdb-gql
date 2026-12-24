#include "gql_memory.hpp"

#include "gql_csr.hpp"
#include "gql_projection.hpp"
#include "gql_topology.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"

namespace duckdb {

static bool TryReserve(BufferManager &manager, idx_t bytes) {
	try {
		manager.ReserveMemory(bytes);
		return true;
	} catch (const OutOfMemoryException &) {
		return false;
	}
}

bool GqlMemoryReservation::TryGrow(ClientContext &context, idx_t more) {
	if (more == 0) {
		return true;
	}
	// The one of the database, as what is cached outlives the connection.
	auto &buffers = BufferManager::GetBufferManager(DatabaseInstance::GetDatabase(context));
	if (!TryReserve(buffers, more)) {
		GqlDropIdleProjections(context);
		GqlReleaseIdleTopologies(context);
		GqlDropIdleCsrs(context);
		if (!TryReserve(buffers, more)) {
			return false;
		}
	}
	manager = buffers;
	bytes += more;
	return true;
}

void GqlMemoryReservation::Grow(ClientContext &context, idx_t more, const string &purpose) {
	if (TryGrow(context, more)) {
		return;
	}
	auto &buffers = BufferManager::GetBufferManager(DatabaseInstance::GetDatabase(context));
	throw OutOfMemoryException("%s needs %s, but only %s of the memory limit of %s is free. Raise memory_limit, or "
	                           "restrict the graph with vertex_label and edge_label",
	                           purpose, StringUtil::BytesToHumanReadableString(more),
	                           StringUtil::BytesToHumanReadableString(
	                               buffers.GetMaxMemory() - MinValue(buffers.GetMaxMemory(), buffers.GetUsedMemory())),
	                           StringUtil::BytesToHumanReadableString(buffers.GetMaxMemory()));
}

idx_t GqlMemoryReservation::GrowPerWorker(ClientContext &context, idx_t workers, idx_t each, const string &purpose) {
	Grow(context, each, purpose);
	idx_t granted = 1;
	while (granted < workers && TryGrow(context, each)) {
		granted++;
	}
	return granted;
}

void GqlMemoryReservation::Shrink(idx_t less) {
	less = MinValue(less, bytes);
	if (less > 0) {
		manager->FreeReservedMemory(less);
		bytes -= less;
	}
}

} // namespace duckdb
