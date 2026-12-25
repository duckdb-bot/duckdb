//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/transaction/transaction_manager.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_set.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/atomic.hpp"

namespace duckdb {

class AttachedDatabase;
class ClientContext;
class Context;
class MetaTransaction;
class Catalog;
struct ClientLockWrapper;
class DatabaseInstance;
class Transaction;

//! What a transaction manager holds for a commit that it prepared. The caller of PrepareCommit owns it
class PreparedCommit {
public:
	virtual ~PreparedCommit() = default;
};

//! The Transaction Manager is responsible for creating and managing
//! transactions
class TransactionManager {
public:
	explicit TransactionManager(AttachedDatabase &db);
	virtual ~TransactionManager();

	//! Start a new transaction as part of the given meta transaction
	virtual Transaction &StartTransaction(Context &context, MetaTransaction &meta_transaction) = 0;
	//! Commit the given transaction. Returns a non-empty error message on failure.
	virtual ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) = 0;
	//! Rollback the given transaction
	virtual void RollbackTransaction(ClientContext &context, Transaction &transaction) = 0;
	//! Does the part of a commit that can fail on what the transaction changed, before another database commits.
	//! The caller keeps the prepared commit until CommitTransaction or RollbackTransaction has ended the
	//! transaction, or gives it up without either when the database was invalidated.
	virtual ErrorData PrepareCommit(ClientContext &context, Transaction &transaction,
	                                shared_ptr<PreparedCommit> &prepared);

	virtual void Checkpoint(ClientContext &context, bool force = false) = 0;

	static TransactionManager &Get(AttachedDatabase &db);

	virtual bool IsDuckTransactionManager() {
		return false;
	}

	AttachedDatabase &GetDB() {
		return db;
	}

protected:
	//! The attached database
	AttachedDatabase &db;

public:
	template <class TARGET>
	TARGET &Cast() {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		D_ASSERT(dynamic_cast<const TARGET *>(this));
		return reinterpret_cast<const TARGET &>(*this);
	}
};

} // namespace duckdb
