//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/transaction/commit_state.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/transaction/undo_buffer.hpp"
#include "duckdb/common/vector_size.hpp"
#include "duckdb/common/enums/index_removal_type.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/storage/block.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/execution/index/removal_load_state.hpp"

namespace duckdb {
class Context;
class BlockManager;
class CatalogEntry;
class TableIndexList;
class DataChunk;
class DuckTransaction;
class DuckTransactionManager;
class WriteAheadLog;
class ClientContext;

struct DataTableInfo;
class DataTable;
struct DeleteInfo;
struct UpdateInfo;

enum class CommitMode { COMMIT, REVERT_COMMIT };

//! An index that has been marked for removal from a table's index list once the commit chain succeeds.
struct PendingIndexRemoval {
	reference<TableIndexList> indexes;
	idx_t index_oid;
};

//! Accumulates block marks and index removals during commit so they can be applied together once the
//! commit chain has succeeded and FlushCommit() has been called, since these are side effects that can't be reverted
//! if we need to rollback a transaction.
class CommitDropState {
public:
	explicit CommitDropState(optional_ptr<BlockManager> block_manager);

public:
	//! Register an on-disk block to mark as modified during FinalizeCommit.
	void DropBlock(block_id_t block_id);
	//! Register a dropped table, whose on-disk blocks are registered when the commit is finalized.
	void DropTable(shared_ptr<DataTable> table);
	//! Registers the on-disk blocks of dropped tables. Marks nothing, so a failure leaves nothing freed
	void FreeTables(const vector<shared_ptr<DataTable>> &tables);
	//! Register an index to be removed from a table's index list during FinalizeCommit. Index removal will drop in
	//! memory index data and also marks all blocks on disk as free blocks allowing for reclamation. Block marking for
	//! indexes is handled implicitly along destruction paths for index memory.
	void RemoveIndex(TableIndexList &indexes, idx_t index_oid);
	//! Finalize accumulated block marks and index removals.
	void FinalizeCommit();
	//! Finalize a commit: also frees the dropped tables, or hands them over to a running checkpoint.
	void FinalizeCommit(DuckTransactionManager &transaction_manager);
	//! True if no work has been queued.
	bool Empty() const;

private:
	optional_ptr<BlockManager> block_manager;
	vector<block_id_t> dropped_block_ids;
	vector<PendingIndexRemoval> pending_index_removals;
	vector<shared_ptr<DataTable>> dropped_tables;
};

struct IndexDataRemover {
public:
	explicit IndexDataRemover(DuckTransaction &transaction, Context &context, IndexRemovalType removal_type);

	//! Notes the table and the rows of a delete for LoadsFirst
	void MeasureForDelete(DeleteInfo &info);
	//! Whether the parts of the indexes of the noted tables that are on disk and not in memory may be larger together
	//! than the free memory of the buffer pool
	bool LoadsFirst();
	//! Loads what the removal of the deleted rows reads of the indexes, for a table that LoadsFirst kept. Changes
	//! nothing, so unlike the removal it can fail
	void LoadForDelete(DeleteInfo &info);
	//! Removes the deleted rows from the indexes; returns true if they stay in deleted_rows_in_use
	bool PushDelete(DeleteInfo &info);
	void Verify();

private:
	//! Whether the rows of a delete can be read for the indexes through the version of the table that the delete was
	//! made on. Not when the table was altered since and the transaction built an index of it, which can be over
	//! columns that the version does not have
	bool ReadsThroughVersion(DataTable &version_table);
	//! Writes the row numbers of the deleted rows, returns how many there are
	static idx_t GetRowNumbers(DeleteInfo &info, row_t *row_numbers);
	void Flush(DataTable &table, row_t *row_numbers, idx_t count);

private:
	DuckTransaction &transaction;
	// data for index cleanup
	Context &context;
	//! While committing, we remove data from any indexes that was deleted
	IndexRemovalType removal_type;
	DataChunk chunk;
	//! The tables whose indexes the commit removes rows from. The versions of an altered table share their indexes
	reference_set_t<DataTableInfo> load_tables;
	//! How many rows the commit removes from them
	idx_t deleted_rows = 0;
	//! What the load pass has read already
	RemovalLoadState load_state;
	//! Debug mode only - list of indexes to verify
	reference_map_t<DataTable, shared_ptr<DataTableInfo>> verify_indexes;
};

class CommitState {
public:
	explicit CommitState(DuckTransaction &transaction, transaction_t commit_id,
	                     ActiveTransactionState transaction_state, CommitMode commit_mode);

public:
	//! Notes what the commit of the entry may read of the indexes on disk. Called for the entries in their order
	//! before LoadsFirst. Returns false for a catalog entry that the commit refuses, behind which it commits nothing.
	//! Throws the conflict of the commit for rows of a table that another transaction changed
	bool MeasureEntry(UndoFlags type, data_ptr_t data);
	//! Whether what the entries may read of the indexes on disk may not fit into memory together
	bool LoadsFirst();
	//! Loads what the commit of the entry reads of the indexes on disk. Called for the entries in their order before
	//! the first one is committed, so that a failure leaves nothing to revert. Returns and throws like MeasureEntry
	bool LoadEntry(UndoFlags type, data_ptr_t data);
	void CommitEntry(UndoFlags type, data_ptr_t data, CommitInfo &info);
	void RevertCommit(UndoFlags type, data_ptr_t data);
	void Flush();
	void Verify();
	static IndexRemovalType GetIndexRemovalType(ActiveTransactionState transaction_state, CommitMode commit_mode);

private:
	void CommitEntryDrop(CatalogEntry &entry, data_ptr_t extra_data, CommitInfo &info);
	//! Whether the commit refuses a catalog entry because another transaction reverted its table or made something
	//! that depends on what the entry drops or alters. Throws for rows of a table that another transaction changed.
	//! That one can roll back before the commit gets to the entry, so this conflict is not left to the commit
	bool RefusesEntry(UndoFlags type, data_ptr_t data);
	bool RefusesCatalogEntry(CatalogEntry &old_entry);
	//! Returns true if the deleted rows stay in deleted_rows_in_use until cleanup
	bool CommitDelete(DeleteInfo &info, transaction_t old_id);

private:
	DuckTransaction &transaction;
	transaction_t commit_id;
	IndexDataRemover index_data_remover;
};

} // namespace duckdb
