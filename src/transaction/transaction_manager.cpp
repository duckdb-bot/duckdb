#include "duckdb/transaction/transaction_manager.hpp"

namespace duckdb {

TransactionManager::TransactionManager(AttachedDatabase &db) : db(db) {
}

TransactionManager::~TransactionManager() {
}

ErrorData TransactionManager::PrepareCommit(ClientContext &, Transaction &, shared_ptr<PreparedCommit> &) {
	return ErrorData();
}

} // namespace duckdb
