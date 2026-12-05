#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/planner/expression_binder/index_binder.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/error_data.hpp"

#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding.hpp"
#include "duckdb/planner/column_qualifier.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/execution/index/unbound_index.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/function/cast/bound_cast_data.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/storage/index_storage_info.hpp"
#include "duckdb/storage/storage_manager.hpp"

namespace duckdb {

namespace {

//! The storage version the keys of an index are written with: the version its stored data records (the ART saves the
//! version it was created under, an index written before v1.5.0 records none), or the version of the database for an
//! index that is being created. The version stays with the index when the database is upgraded to a newer storage
//! version, since the stored keys keep their types.
StorageVersion IndexKeyStorageVersion(AttachedDatabase &db, optional_ptr<const IndexStorageInfo> storage_info) {
	if (storage_info && storage_info->IsValid()) {
		auto entry = storage_info->options.find("storage_version");
		if (entry == storage_info->options.end()) {
			return StorageVersion::INVALID;
		}
		return static_cast<StorageVersion>(entry->second.GetValue<uint64_t>());
	}
	return db.GetStorageManager().GetStorageVersion();
}

//! Whether the keys of an index of the storage version are bound within 38 digits: the engines of the storage versions
//! before wide decimals bind every decimal key that way, and the keys they store have those types
bool KeysPredateWideDecimals(StorageVersion key_version) {
	return StorageManager::IsPriorToVersion(Decimal::WIDE_VERSION_ADDED, key_version);
}

//! The width the keys of the storage version are bound within, in place of the max_decimal_width setting, so that
//! every session binds a key to the same types: 38 digits before wide decimals, as the engines of those versions bind
//! them, and the uint32_t range of the width from then on, so that the key types follow from the column types alone
uint32_t KeyDecimalWidth(StorageVersion key_version) {
	if (KeysPredateWideDecimals(key_version)) {
		return Decimal::MAX_WIDTH_INT128;
	}
	return NumericLimits<uint32_t>::Maximum();
}

//! The hint of the errors a wider type raises while binding keys of the storage version, if it bounds them
string KeyDecimalWidthReason(StorageVersion key_version) {
	if (!KeysPredateWideDecimals(key_version)) {
		return string();
	}
	return StringUtil::Format("index keys of storage version %s are bound within %d digits, as the engines of that "
	                          "version bind them; upgrade the database to storage version %s or later for wider keys",
	                          GetStorageVersionName(key_version, false), Decimal::MAX_WIDTH_INT128,
	                          GetStorageVersionName(Decimal::WIDE_VERSION_ADDED, false));
}

//! Binds the keys within the decimal width of their storage version while it lives, in place of the setting
struct KeyDecimalWidthScope {
	KeyDecimalWidthScope(Binder &binder_p, StorageVersion key_version)
	    : binder(binder_p), reason(KeyDecimalWidthReason(key_version)),
	      limit(KeyDecimalWidth(key_version), reason.c_str()), previous(binder_p.GetFixedDecimalWidthLimit()) {
		binder.SetDecimalWidthLimit(&limit);
	}
	~KeyDecimalWidthScope() {
		binder.SetDecimalWidthLimit(previous);
	}

	Binder &binder;
	const string reason;
	const DecimalWidthLimit limit;
	optional_ptr<const DecimalWidthLimit> previous;
};

//! The first expression of a wide decimal type within the key, if any: the engines before wide decimals bind every
//! subexpression within 38 digits, so a wide intermediate changes the computed key as much as a wide result
optional_ptr<const Expression> FindWideDecimalExpression(const Expression &expr) {
	if (StorageManager::ContainsWideDecimal(expr.GetReturnType())) {
		return &expr;
	}
	optional_ptr<const Expression> result;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (!result) {
			result = FindWideDecimalExpression(child);
		}
	});
	return result;
}

optional_ptr<const Expression> FindWideDecimalExpression(const vector<unique_ptr<Expression>> &keys) {
	for (auto &key : keys) {
		auto wide = FindWideDecimalExpression(*key);
		if (wide) {
			return wide;
		}
	}
	return nullptr;
}

//! The element type of a LIST or ARRAY
const LogicalType &NestedChildType(const LogicalType &type) {
	return type.id() == LogicalTypeId::ARRAY ? ArrayType::GetChildType(type) : ListType::GetChildType(type);
}

bool IsNestedList(const LogicalType &type) {
	return type.id() == LogicalTypeId::LIST || type.id() == LogicalTypeId::ARRAY;
}

bool IsBignumDecimalPair(const LogicalType &a, const LogicalType &b) {
	return a.id() == LogicalTypeId::BIGNUM && b.id() == LogicalTypeId::DECIMAL;
}

//! Whether the cast converts a BIGNUM to a DECIMAL or a DECIMAL to a BIGNUM, the types themselves
bool IsBignumDecimalCast(const LogicalType &source, const LogicalType &target) {
	return IsBignumDecimalPair(source, target) || IsBignumDecimalPair(target, source);
}

//! A STRUCT or a TUPLE (an unnamed struct): the cast between them pairs the fields
bool IsStructOrTuple(const LogicalType &type) {
	return type.id() == LogicalTypeId::STRUCT || type.id() == LogicalTypeId::TUPLE;
}

bool CastsBetweenBignumAndDecimal(ClientContext &context, const LogicalType &source, const LogicalType &target);

//! The member of a UNION a cast promotes its source to: the member the source casts to implicitly at the lowest cost,
//! none when no member or several members do (the cast does not bind then)
optional_ptr<const LogicalType> PromotedUnionMember(ClientContext &context, const LogicalType &source,
                                                    const LogicalType &target) {
	optional_ptr<const LogicalType> result;
	auto best_cost = NumericLimits<int64_t>::Maximum();
	bool ambiguous = false;
	for (idx_t i = 0; i < UnionType::GetMemberCount(target); i++) {
		auto &member = UnionType::GetMemberType(target, i);
		const auto cost = CastFunctionSet::ImplicitCastCost(context, source, member);
		if (cost < 0 || cost > best_cost) {
			continue;
		}
		ambiguous = cost == best_cost;
		best_cost = cost;
		result = &member;
	}
	return ambiguous ? nullptr : result;
}

//! Whether every member of a source UNION has a member of its name in the target UNION
bool UnionMembersMatchByName(const LogicalType &source, const LogicalType &target) {
	for (idx_t i = 0; i < UnionType::GetMemberCount(source); i++) {
		auto &name = UnionType::GetMemberName(source, i);
		bool found = false;
		for (idx_t j = 0; j < UnionType::GetMemberCount(target); j++) {
			if (UnionType::GetMemberName(target, j) == name) {
				found = true;
				break;
			}
		}
		if (!found) {
			return false;
		}
	}
	return true;
}

//! Whether a cast to a UNION converts between BIGNUM and DECIMAL in the members it selects: a source UNION whose
//! members all have a name in the target pairs the members by name, any other source is promoted into the member it
//! casts to implicitly (union_casts.cpp)
bool UnionCastsBetweenBignumAndDecimal(ClientContext &context, const LogicalType &source, const LogicalType &target) {
	if (source.id() == LogicalTypeId::UNION && UnionMembersMatchByName(source, target)) {
		for (idx_t i = 0; i < UnionType::GetMemberCount(source); i++) {
			auto &name = UnionType::GetMemberName(source, i);
			for (idx_t j = 0; j < UnionType::GetMemberCount(target); j++) {
				if (UnionType::GetMemberName(target, j) == name &&
				    CastsBetweenBignumAndDecimal(context, UnionType::GetMemberType(source, i),
				                                 UnionType::GetMemberType(target, j))) {
					return true;
				}
			}
		}
		return false;
	}
	auto member = PromotedUnionMember(context, source, target);
	return member && CastsBetweenBignumAndDecimal(context, source, *member);
}

//! Whether a cast converts between BIGNUM and DECIMAL, the types themselves or the children the cast pairs: the
//! elements of lists and arrays, the keys and values of maps, the struct fields the cast matches, every field of a
//! STRUCT cast to a MAP with the value type, and the union members the cast selects; the engines before wide decimals
//! have no such cast
bool CastsBetweenBignumAndDecimal(ClientContext &context, const LogicalType &source, const LogicalType &target) {
	if (IsBignumDecimalCast(source, target)) {
		return true;
	}
	if (IsNestedList(source) && IsNestedList(target)) {
		return CastsBetweenBignumAndDecimal(context, NestedChildType(source), NestedChildType(target));
	}
	if (source.id() == LogicalTypeId::MAP && target.id() == LogicalTypeId::MAP) {
		return CastsBetweenBignumAndDecimal(context, MapType::KeyType(source), MapType::KeyType(target)) ||
		       CastsBetweenBignumAndDecimal(context, MapType::ValueType(source), MapType::ValueType(target));
	}
	if (source.id() == LogicalTypeId::STRUCT && target.id() == LogicalTypeId::MAP) {
		auto &value_type = MapType::ValueType(target);
		for (auto &field : StructType::GetChildTypes(source)) {
			if (CastsBetweenBignumAndDecimal(context, field.second, value_type)) {
				return true;
			}
		}
		return false;
	}
	if (target.id() == LogicalTypeId::UNION) {
		return UnionCastsBetweenBignumAndDecimal(context, source, target);
	}
	if (!IsStructOrTuple(source) || !IsStructOrTuple(target)) {
		return false;
	}
	// the fields the cast pairs: by name between named structs, else by position; a cast that does not bind pairs none
	auto mapping = StructBoundCastData::GetFieldMapping(source, target);
	if (mapping.kind != StructCastFieldMapping::MatchKind::VALID) {
		return false;
	}
	auto &source_children = StructType::GetChildTypes(source);
	auto &target_children = StructType::GetChildTypes(target);
	for (idx_t i = 0; i < mapping.source_indexes.size(); i++) {
		auto &source_child = source_children[mapping.source_indexes[i]].second;
		auto &target_child = target_children[mapping.target_indexes[i]].second;
		if (CastsBetweenBignumAndDecimal(context, source_child, target_child)) {
			return true;
		}
	}
	return false;
}

//! Why the engines before wide decimals compute other keys for the expressions than this engine, empty when they
//! agree: those engines bind every decimal within 38 digits and have no cast between BIGNUM and DECIMAL
string DescribeLegacyKeyDifference(const vector<unique_ptr<Expression>> &keys, const IndexKeyBinding &binding) {
	auto wide = FindWideDecimalExpression(keys);
	if (wide) {
		return StringUtil::Format("%s binds to %s, those engines bind decimal keys within %d digits", wide->ToString(),
		                          wide->GetReturnType().ToString(), Decimal::MAX_WIDTH_INT128);
	}
	return binding.legacy_cast;
}

//! A stored index whose keys the engines of its storage version computed otherwise would leave the stored keys
//! unmatched (a UNIQUE index would accept duplicates), so it is not bound until it is created again
void ThrowMismatchedStoredKey(const UnboundIndex &unbound_index, StorageVersion key_version, const string &difference) {
	auto &name = unbound_index.GetIndexName();
	throw BinderException("Cannot bind index %s on table %s: the index was stored at storage version %s, whose engines "
	                      "compute other keys for its expression (%s), so the stored keys differ from the keys this "
	                      "engine computes. DROP INDEX %s and CREATE it again; until then writes to the table fail, as "
	                      "does a CHECKPOINT after writes replayed from the write-ahead log",
	                      name, unbound_index.GetTableName(), GetStorageVersionName(key_version, false), difference,
	                      name);
}

//! The types the keys of an index were stored with, from the record of the index: a record that is not a list of
//! types is a damaged file
vector<LogicalType> ReadStoredKeyTypes(const UnboundIndex &unbound_index, const Value &record) {
	auto corrupt = [&](const string &what) {
		return DataCorruptionException("Corrupt index %s on table %s: the record of the types of its keys %s",
		                               unbound_index.GetIndexName(), unbound_index.GetTableName(), what);
	};
	if (record.IsNull() || record.type().id() != LogicalTypeId::LIST ||
	    ListType::GetChildType(record.type()).id() != LogicalTypeId::TYPE) {
		throw corrupt(StringUtil::Format("is not a list of types (%s)", record.ToSQLString()));
	}
	vector<LogicalType> result;
	for (auto &stored : ListValue::GetChildren(record)) {
		if (stored.IsNull()) {
			throw corrupt("holds a NULL");
		}
		try {
			result.push_back(TypeValue::GetType(stored));
		} catch (std::exception &ex) {
			throw corrupt(StringUtil::Format("holds a type that cannot be read: %s", ErrorData(ex).RawMessage()));
		}
	}
	return result;
}

//! Whether keys stored with a type are encoded like the keys an expression of another type computes: the types are
//! the same, or decimals of the same scale and physical type, whose width does not enter the encoding
bool StoredKeyTypeMatches(const LogicalType &stored, const LogicalType &bound) {
	if (stored == bound) {
		return true;
	}
	if (stored.id() != LogicalTypeId::DECIMAL || bound.id() != LogicalTypeId::DECIMAL) {
		return false;
	}
	return stored.InternalType() == bound.InternalType() &&
	       DecimalType::GetScale(stored) == DecimalType::GetScale(bound);
}

//! Why the stored keys of an index stored from the storage version of wide decimals on cannot be matched by the keys
//! its expressions compute now, empty when they can. The stored keys are encoded from the types the expressions were
//! bound to, which the index records: an expression that binds to another type now (the result type of a function is
//! decided by the engine that binds it) computes keys of another encoding. The engines of that storage version that
//! stored no record bound the same column types, so their keys over plain columns match; the type their key
//! expressions had is unknown
string DescribeStoredKeyTypeDifference(const UnboundIndex &unbound_index, const vector<unique_ptr<Expression>> &keys,
                                       const IndexStorageInfo &storage_info) {
	auto entry = storage_info.options.find("key_types");
	if (entry == storage_info.options.end()) {
		for (auto &key : keys) {
			if (key->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF &&
			    key->GetExpressionClass() != ExpressionClass::BOUND_REF) {
				return StringUtil::Format("the index does not record the types of its stored keys, and the type of "
				                          "its key expression %s (%s now) is decided by the engine that binds it",
				                          key->ToString(), key->GetReturnType().ToString());
			}
		}
		return string();
	}
	auto stored_types = ReadStoredKeyTypes(unbound_index, entry->second);
	if (stored_types.size() != keys.size()) {
		return StringUtil::Format("the index stores %llu keys, its definition has %llu", stored_types.size(),
		                          keys.size());
	}
	for (idx_t i = 0; i < keys.size(); i++) {
		auto &type = keys[i]->GetReturnType();
		if (!StoredKeyTypeMatches(stored_types[i], type)) {
			return StringUtil::Format("the stored keys of %s have the type %s, the expression binds to %s now",
			                          keys[i]->ToString(), stored_types[i].ToString(), type.ToString());
		}
	}
	return string();
}

void ThrowMismatchedStoredKeyType(const UnboundIndex &unbound_index, const string &difference) {
	auto &name = unbound_index.GetIndexName();
	throw BinderException(
	    "Cannot bind index %s on table %s: %s, so the stored keys cannot be matched with the keys this "
	    "engine computes. DROP INDEX %s and CREATE it again; until then writes to the table fail, as does "
	    "a CHECKPOINT after writes replayed from the write-ahead log",
	    name, unbound_index.GetTableName(), difference, name);
}

//! The keys of a new index are stored at the storage version of its database: a key the engines of that version
//! compute otherwise is refused, like a column type they cannot read, so that they compute the stored keys
void CheckNewKeys(AttachedDatabase &db, const vector<unique_ptr<Expression>> &keys, const IndexKeyBinding &binding) {
	if (!KeysPredateWideDecimals(binding.version)) {
		return;
	}
	auto &storage = db.GetStorageManager();
	auto wide = FindWideDecimalExpression(keys);
	if (wide) {
		throw InvalidInputException(
		    storage.GetUnsupportedDecimalWidthReason(wide->GetReturnType(), "index key expressions"));
	}
	if (!binding.legacy_cast.empty()) {
		throw InvalidInputException(storage.GetUnsupportedPriorToVersionReason(
		    "Index key expressions with a cast between BIGNUM and DECIMAL", Decimal::WIDE_VERSION_ADDED));
	}
}

//! Registers the keys being bound with the binder for the duration of the scope
struct IndexKeyBindingScope {
	IndexKeyBindingScope(optional_ptr<IndexKeyBinding> &slot_p, IndexKeyBinding &binding) : slot(slot_p) {
		D_ASSERT(!slot);
		slot = &binding;
	}
	~IndexKeyBindingScope() {
		slot = nullptr;
	}
	optional_ptr<IndexKeyBinding> &slot;
};

} // namespace

IndexBinder::IndexBinder(Binder &binder, ClientContext &context, optional_ptr<TableCatalogEntry> table,
                         optional_ptr<CreateIndexInfo> info)
    : ExpressionBinder(binder, context), table(table), info(info) {
}

//! Returns a lambda function of the key, if any
static optional_ptr<const BoundFunctionExpression> FindLambdaFunction(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &function = expr.Cast<BoundFunctionExpression>();
		if (function.Function().HasBindLambdaCallback()) {
			return &function;
		}
	}
	optional_ptr<const BoundFunctionExpression> result;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (!result) {
			result = FindLambdaFunction(child);
		}
	});
	return result;
}

static bool IsValidIndexExpression(Binder &binder, const Expression &expr, ErrorData &error) {
	// casts are bound without the binder, so a cast that reads settings such as TimeZone is found in the key
	if (binder.GetStatementProperties().always_require_rebind || expr.RequiresRebind()) {
		error = BinderException("Index keys cannot contain expressions with side effects. They also cannot depend on "
		                        "settings such as TimeZone.");
		return false;
	}
	// Lambda functions require a ClientContext, but the index's expression executor has none, so reject.
	auto lambda_function = FindLambdaFunction(expr);
	if (lambda_function) {
		error = BinderException(*lambda_function, "Index keys cannot contain lambda functions such as %s.",
		                        lambda_function->Function().GetName());
		return false;
	}
	if (!expr.IsConsistent()) {
		error = BinderException("Index keys cannot contain expressions with side effects.");
		return false;
	}
	return true;
}

unique_ptr<BoundIndex> IndexBinder::BindIndex(const UnboundIndex &unbound_index, bool skip_mismatched_keys) {
	auto &index_type_name = unbound_index.GetIndexType();
	// Do we know the type of this index now?
	auto index_type = context.db->config.GetIndexTypes().FindByName(index_type_name);
	if (!index_type) {
		throw MissingExtensionException("Cannot bind index %s, unknown index type '%s'. You need to load the "
		                                "extension that provides this index type before table %s can be modified.",
		                                unbound_index.GetTableName(), index_type_name, unbound_index.GetTableName());
	}

	auto &create_info = unbound_index.GetCreateInfo();
	auto &storage_info = unbound_index.GetStorageInfo();
	auto &parsed_expressions = unbound_index.GetParsedExpressions();

	// bind the parsed expressions to create unbound expressions, within the decimal width of their storage version
	// and as the engines of that version bound them
	IndexKeyBinding binding {IndexKeyStorageVersion(unbound_index.db, storage_info), true, string()};
	auto &properties = binder.GetStatementProperties();
	const auto statement_requires_rebind = properties.always_require_rebind;
	vector<unique_ptr<Expression>> unbound_expressions;
	unbound_expressions.reserve(parsed_expressions.size());
	{
		IndexKeyBindingScope scope(keys, binding);
		KeyDecimalWidthScope key_width(binder, binding.version);
		for (auto &expr : parsed_expressions) {
			auto copy = expr->Copy();
			properties.always_require_rebind = false;
			unbound_expressions.push_back(Bind(copy));
			// Stored keys must satisfy the same requirements as newly created keys.
			ErrorData error;
			if (!IsValidIndexExpression(binder, *unbound_expressions.back(), error)) {
				throw DataCorruptionException("Invalid index %s: %s", create_info.GetIndexName(), error.RawMessage());
			}
		}
	}
	properties.always_require_rebind = statement_requires_rebind;
	if (KeysPredateWideDecimals(binding.version)) {
		auto difference = DescribeLegacyKeyDifference(unbound_expressions, binding);
		if (!difference.empty()) {
			if (skip_mismatched_keys) {
				return nullptr;
			}
			ThrowMismatchedStoredKey(unbound_index, binding.version, difference);
		}
	} else if (storage_info.IsValid()) {
		auto difference = DescribeStoredKeyTypeDifference(unbound_index, unbound_expressions, storage_info);
		if (!difference.empty()) {
			if (skip_mismatched_keys) {
				return nullptr;
			}
			ThrowMismatchedStoredKeyType(unbound_index, difference);
		}
	}

	CreateIndexInput input(context, unbound_index.table_io_manager, unbound_index.db, create_info.constraint_type,
	                       create_info.GetIndexName(), create_info.column_ids, unbound_expressions, storage_info,
	                       create_info.options);

	return index_type->create_instance(input);
}

void IndexBinder::InitCreateIndexInfo(LogicalGet &get, CreateIndexInfo &info, const Identifier &schema) {
	// the schema is taken from the table the index is created on - it can be a nested schema
	InitCreateIndexInfo(get, info);
}

void IndexBinder::InitCreateIndexInfo(LogicalGet &get, CreateIndexInfo &info) {
	auto &column_ids = get.GetColumnIds();
	for (auto &column_id : column_ids) {
		if (column_id.IsRowIdColumn()) {
			throw BinderException("cannot create an index on the rowid");
		}
		auto col_id = column_id.GetPrimaryIndex();
		info.column_ids.push_back(col_id);
		info.scan_types.push_back(get.returned_types[col_id]);
	}

	info.scan_types.emplace_back(LogicalType::ROW_TYPE);
	info.names = get.names;
	// the index lives in the same (possibly nested) schema as the table it is created on
	info.SetQualifiedName(get.GetTable()->schema.GetQualifiedName(info.GetQualifiedName().Name()));
	get.AddColumnId(COLUMN_IDENTIFIER_ROW_ID);
}

//! Writes the names of a key that are resolved to a column of the table as the table and the column, without the
//! database and the schema of the table
static void StoreColumnNames(unique_ptr<ParsedExpression> &expr, const vector<Identifier> &table_names) {
	if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &names = expr->Cast<ColumnRefExpression>().ColumnNames();
		if (names.size() != table_names.size() + 1) {
			return;
		}
		for (idx_t i = 0; i < table_names.size(); i++) {
			if (!(names[i] == table_names[i])) {
				return;
			}
		}
		expr = make_uniq<ColumnRefExpression>(names.back(), table_names.back());
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { StoreColumnNames(child, table_names); });
}

//! Collects the places of a key that could name the row of the table, which are a column reference that ends in the
//! name of the table and a call on a value of that name. A place holds the positions of the children that lead to it
static void FindRowCandidates(const ParsedExpression &expr, const Identifier &table_name, vector<idx_t> &place,
                              vector<vector<idx_t>> &candidates) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		if (expr.Cast<ColumnRefExpression>().ColumnNames().back() == table_name) {
			candidates.push_back(place);
		}
	} else if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		if (expr.Cast<FunctionExpression>().GetQualifiedName().Schema() == table_name) {
			candidates.push_back(place);
		}
	}
	idx_t position = 0;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		place.push_back(position++);
		FindRowCandidates(child, table_name, place, candidates);
		place.pop_back();
	});
}

//! The expression of a key at a place
static unique_ptr<ParsedExpression> &ExpressionAt(unique_ptr<ParsedExpression> &key, const vector<idx_t> &place) {
	reference<unique_ptr<ParsedExpression>> current(key);
	for (auto position : place) {
		optional_ptr<unique_ptr<ParsedExpression>> next;
		idx_t index = 0;
		ParsedExpressionIterator::EnumerateChildren(*current.get(), [&](unique_ptr<ParsedExpression> &child) {
			if (index++ == position) {
				next = &child;
			}
		});
		if (!next) {
			throw InternalException("ExpressionAt - the key has no expression at this place");
		}
		current = *next;
	}
	return current.get();
}

//! What the lambdas around a place say about the name in it
enum class LambdaScope : uint8_t {
	//! No lambda gives the name another meaning
	NONE,
	//! The name is a parameter of a lambda
	PARAMETER,
	//! The name depends on an arrow, which is a lambda or a JSON arrow until it is bound
	ARROW
};

struct LambdaPlace {
	LambdaScope scope = LambdaScope::NONE;
	//! The place of the name on the left of the arrow
	vector<idx_t> arrow_name;
	//! The count of positions that lead to the expression that holds the arrow
	idx_t arrow_scope_depth = 0;
};

//! Whether a lambda has a parameter of the name that a place holds, as a column reference or as the value that a
//! call is made on. Gives the positions that lead from the lambda to that parameter
static bool DeclaresParameter(const LambdaExpression &lambda, const ParsedExpression &name, vector<idx_t> &parameter) {
	Identifier bare_name;
	if (name.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &names = name.Cast<ColumnRefExpression>().ColumnNames();
		if (names.size() != 1) {
			return false;
		}
		bare_name = names[0];
	} else {
		auto &qualified_name = name.Cast<FunctionExpression>().GetQualifiedName();
		if (!qualified_name.Catalog().empty()) {
			return false;
		}
		bare_name = qualified_name.Schema();
	}
	string error;
	auto parameters = lambda.ExtractColumnRefExpressions(error);
	if (!error.empty()) {
		return false;
	}
	const bool is_list = lambda.Left().GetExpressionClass() != ExpressionClass::COLUMN_REF;
	for (idx_t i = 0; i < parameters.size(); i++) {
		auto &names = parameters[i].get().Cast<ColumnRefExpression>().ColumnNames();
		if (names.size() == 1 && names[0] == bare_name) {
			parameter.push_back(0);
			if (is_list) {
				parameter.push_back(i);
			}
			return true;
		}
	}
	return false;
}

//! Looks at the lambdas around a place. With the lambda keyword the parameters are known. An arrow is a lambda or a
//! JSON arrow until it is bound, so a name that is or could be a parameter of an arrow depends on its left side
static LambdaPlace FindLambdaScope(const ParsedExpression &key, const vector<idx_t> &place,
                                   const ParsedExpression &name) {
	LambdaPlace result;
	reference<const ParsedExpression> current(key);
	for (idx_t depth = 0; depth < place.size(); depth++) {
		if (current.get().GetExpressionClass() == ExpressionClass::LAMBDA) {
			auto &lambda = current.get().Cast<LambdaExpression>();
			const bool is_arrow = lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD;
			const bool on_the_left = place[depth] == 0;
			vector<idx_t> parameter;
			string error;
			bool depends_on_arrow = false;
			if (on_the_left) {
				if (!is_arrow) {
					result.scope = LambdaScope::PARAMETER;
					return result;
				}
				// the left side of a JSON arrow can be any expression, the parameters of a lambda are names
				lambda.ExtractColumnRefExpressions(error);
				if (error.empty()) {
					depends_on_arrow = true;
					parameter.insert(parameter.end(), place.begin() + NumericCast<int64_t>(depth), place.end());
				}
			} else if (DeclaresParameter(lambda, name, parameter)) {
				if (!is_arrow) {
					result.scope = LambdaScope::PARAMETER;
					return result;
				}
				depends_on_arrow = true;
			}
			if (depends_on_arrow) {
				if (result.scope == LambdaScope::ARROW) {
					// arrows inside arrows stay as they are written
					result.scope = LambdaScope::PARAMETER;
					return result;
				}
				result.scope = LambdaScope::ARROW;
				result.arrow_name.assign(place.begin(), place.begin() + NumericCast<int64_t>(depth));
				result.arrow_name.insert(result.arrow_name.end(), parameter.begin(), parameter.end());
				result.arrow_scope_depth = depth == 0 ? 0 : depth - 1;
			}
		}
		optional_ptr<const ParsedExpression> next;
		idx_t index = 0;
		ParsedExpressionIterator::EnumerateChildren(current.get(), [&](const ParsedExpression &child) {
			if (index++ == place[depth]) {
				next = &child;
			}
		});
		if (!next) {
			throw InternalException("FindLambdaScope - the key has no expression at this place");
		}
		current = *next;
	}
	return result;
}

//! Puts a value in the place of a name that could be the row. A call on that name gets the value as its first
//! argument, as in the bind of such a call
static void ReplaceRowName(unique_ptr<ParsedExpression> &expr, unique_ptr<ParsedExpression> value) {
	if (expr->GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &function = expr->Cast<FunctionExpression>();
		function.GetArgumentsMutable().insert(function.GetArgumentsMutable().begin(), std::move(value));
		function.SetQualifiedName(QualifiedName(function.GetQualifiedName().Name()));
		return;
	}
	value->SetAlias(expr->GetAlias());
	value->SetQueryLocation(expr->GetQueryLocation());
	expr = std::move(value);
}

//! Whether a name that could be the row is the row of the table when it is resolved on its own, without the key
//! around it. For a call it is the value that the function is called on
static bool NamesRowOnItsOwn(Binder &key_binder, const ParsedExpression &expr) {
	ColumnQualifier qualifier(key_binder);
	unique_ptr<ParsedExpression> value;
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto call = expr.Copy();
		auto &function = call->Cast<FunctionExpression>();
		if (ExpressionBinder::IsUnnestFunction(function.FunctionName())) {
			// the binder does not resolve the qualifier of such a call
			return false;
		}
		const auto argument_count = function.GetArguments().size();
		qualifier.QualifyFunction(function);
		if (function.GetArguments().size() != argument_count + 1) {
			// the qualifier is no value that the function is called on
			return false;
		}
		value = std::move(function.GetArgumentsMutable()[0].GetExpressionMutable());
	} else {
		ErrorData error;
		auto name = expr.Copy();
		value = qualifier.QualifyColumnName(name->Cast<ColumnRefExpression>(), error);
	}
	return value && value->GetExpressionClass() == ExpressionClass::FUNCTION &&
	       value->Cast<FunctionExpression>().FunctionName() == "struct_pack";
}

IndexBinder::KeyCopy IndexBinder::BindKeyCopy(Binder &key_binder, const ParsedExpression &key,
                                              const IndexKeyBinding &key_binding) {
	KeyCopy result;
	IndexBinder index_binder(key_binder, context);
	auto binding = key_binding;
	auto &properties = key_binder.GetStatementProperties();
	properties.always_require_rebind = false;
	IndexKeyBindingScope scope(index_binder.keys, binding);
	KeyDecimalWidthScope key_width(key_binder, binding.version);
	auto copy = key.Copy();
	try {
		result.bound = index_binder.Bind(copy);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		switch (error.Type()) {
		case ExceptionType::FATAL:
		case ExceptionType::INTERRUPT:
		case ExceptionType::OUT_OF_MEMORY:
			throw;
		default:
			return KeyCopy();
		}
	}
	result.requires_rebind = properties.always_require_rebind;
	result.legacy_cast = binding.legacy_cast;
	return result;
}

void IndexBinder::StoreRowColumns(CreateIndexInfo &info, TableCatalogEntry &table_entry,
                                  const IndexKeyBinding &key_binding) {
	vector<vector<vector<idx_t>>> candidates(info.expressions.size());
	bool has_candidates = false;
	for (idx_t i = 0; i < info.expressions.size(); i++) {
		vector<idx_t> place;
		FindRowCandidates(*info.expressions[i], table_entry.name, place, candidates[i]);
		has_candidates = has_candidates || !candidates[i].empty();
	}
	if (!has_candidates) {
		return;
	}
	// The binder decides what a name is. It is asked in a binder of its own that has the table as the statement
	// has it, so that nothing of these binds reaches the statement
	auto key_binder = Binder::CreateBinder(context);
	key_binder->EntryRetriever().Inherit(binder.EntryRetriever());
	key_binder->EntryRetriever().SetCallback(nullptr);
	vector<Identifier> names;
	vector<LogicalType> types;
	for (auto &column : table_entry.GetColumns().Logical()) {
		names.push_back(column.Name());
		types.push_back(column.Type());
	}
	vector<ColumnIndex> bound_column_ids;
	unique_ptr<ParsedExpression> row;
	try {
		key_binder->bind_context.AddBaseTable(key_binder->GenerateTableIndex(), Identifier(), names, types,
		                                      bound_column_ids, table_entry);
		auto &alias = key_binder->bind_context.GetBindingsList()[0]->GetBindingAlias();
		vector<Identifier> table_names;
		if (!alias.GetCatalog().empty()) {
			table_names.push_back(alias.GetCatalog());
		}
		for (auto &schema : alias.GetSchemaPath()) {
			table_names.push_back(schema);
		}
		table_names.push_back(alias.GetAlias());
		// the row as the struct of the columns that the table has now
		ColumnRefExpression row_name(table_names);
		ColumnQualifier qualifier(*key_binder);
		row = qualifier.CreateStructPack(row_name);
		if (row) {
			StoreColumnNames(row, table_names);
		}
	} catch (std::exception &ex) {
		ErrorData error(ex);
		switch (error.Type()) {
		case ExceptionType::FATAL:
		case ExceptionType::INTERRUPT:
		case ExceptionType::OUT_OF_MEMORY:
			throw;
		default:
			return;
		}
	}
	if (!row) {
		return;
	}
	// An expression that an index key cannot hold, so a bind raises wherever it reads this marker
	const WindowExpression marker(INVALID_CATALOG, INVALID_SCHEMA, "row_number");
	for (idx_t i = 0; i < info.expressions.size(); i++) {
		if (candidates[i].empty()) {
			continue;
		}
		auto written = BindKeyCopy(*key_binder, *info.expressions[i], key_binding);
		if (!written.bound) {
			// the bind of the key raises what the key raises
			continue;
		}
		auto stored = info.expressions[i]->Copy();
		bool changed = false;
		// from the last place to the first, because a call that gets an argument moves the places inside it
		for (idx_t c = candidates[i].size(); c > 0; c--) {
			auto &place = candidates[i][c - 1];
			bool names_row = false;
			try {
				names_row = NamesRowOnItsOwn(*key_binder, *ExpressionAt(stored, place));
			} catch (std::exception &ex) {
				ErrorData error(ex);
				switch (error.Type()) {
				case ExceptionType::INTERNAL:
				case ExceptionType::FATAL:
				case ExceptionType::INTERRUPT:
				case ExceptionType::OUT_OF_MEMORY:
					throw;
				default:
					break;
				}
			}
			if (!names_row) {
				// a column of that name, or a qualifier that is no value
				continue;
			}
			auto lambda_place = FindLambdaScope(*stored, place, *ExpressionAt(stored, place));
			if (lambda_place.scope == LambdaScope::PARAMETER) {
				continue;
			}
			if (lambda_place.scope == LambdaScope::ARROW) {
				// The arrow is a JSON arrow, and no lambda, when the expression that holds it reads the name on its
				// left and binds the same with the row there
				auto &name_place = lambda_place.arrow_name;
				const auto scope_depth = NumericCast<int64_t>(lambda_place.arrow_scope_depth);
				vector<idx_t> scope_place(name_place.begin(), name_place.begin() + scope_depth);
				vector<idx_t> name_in_scope(name_place.begin() + scope_depth, name_place.end());
				auto scope = ExpressionAt(stored, scope_place)->Copy();
				auto scope_written = BindKeyCopy(*key_binder, *scope, key_binding);
				auto scope_marked = scope->Copy();
				ReplaceRowName(ExpressionAt(scope_marked, name_in_scope), marker.Copy());
				if (BindKeyCopy(*key_binder, *scope_marked, key_binding).Equals(scope_written)) {
					// the bind does not read the arrow
					continue;
				}
				ReplaceRowName(ExpressionAt(scope, name_in_scope), row->Copy());
				if (!BindKeyCopy(*key_binder, *scope, key_binding).Equals(scope_written)) {
					// the arrow is a lambda
					continue;
				}
			}
			auto with_row = stored->Copy();
			ReplaceRowName(ExpressionAt(with_row, place), row->Copy());
			if (!BindKeyCopy(*key_binder, *with_row, key_binding).Equals(written)) {
				// the bind reads this name as something else than the row
				continue;
			}
			stored = std::move(with_row);
			changed = true;
		}
		if (!changed) {
			continue;
		}
		if (i < info.parsed_expressions.size()) {
			info.parsed_expressions[i] = stored->Copy();
		}
		info.expressions[i] = std::move(stored);
	}
}

unique_ptr<LogicalOperator> IndexBinder::BindCreateIndex(ClientContext &context,
                                                         unique_ptr<CreateIndexInfo> create_index_info,
                                                         TableCatalogEntry &table_entry,
                                                         unique_ptr<LogicalOperator> plan,
                                                         unique_ptr<AlterTableInfo> alter_table_info) {
	// Add the dependencies.
	auto &dependencies = create_index_info->dependencies;
	auto &catalog = table_entry.ParentCatalog();
	SetCatalogLookupCallback([&dependencies, &catalog, &table_entry](CatalogEntry &entry) {
		if (&catalog != &entry.ParentCatalog()) {
			return;
		}
		if (&entry == &table_entry) {
			// indexes do not require CASCADE to be dropped, they are simply always dropped along with the table
			dependencies.AddDependency(entry, DependencyDependentFlags());
			return;
		}
		// other entries the index expressions use (e.g. macros) cannot be dropped, replaced or altered while the index
		// exists (note that blocking alone is the legacy value that is read as non-blocking for indexes)
		dependencies.AddDependency(entry, DependencyDependentFlags().SetBlocking().SetAlterBlocking());
	});

	// Bind the index expressions.
	// The expressions are bound again when the index is loaded, so they cannot depend on the session or the query
	// they are bound in (e.g. now(), getvariable()) - such functions are folded to constants while binding, and
	// decimals are bound within the width of the storage version instead of the max_decimal_width setting.
	auto &db = table_entry.ParentCatalog().GetAttached();
	const auto key_version = db.HasStorageManager() ? IndexKeyStorageVersion(db, nullptr) : StorageVersion::LATEST;
	IndexKeyBinding binding {key_version, false, string()};
	auto &properties = binder.GetStatementProperties();
	const auto statement_requires_rebind = properties.always_require_rebind;
	// a key that reads the row of the table is stored with the columns that the row has
	StoreRowColumns(*create_index_info, table_entry, binding);
	if (db.HasStorageManager()) {
		// the key expressions are stored with the index
		for (auto &expr : create_index_info->expressions) {
			db.GetStorageManager().CheckExpressionEmptyMemberNamesAreSupported(*expr);
		}
	}
	vector<unique_ptr<Expression>> expressions;
	{
		IndexKeyBindingScope scope(keys, binding);
		KeyDecimalWidthScope key_width(binder, key_version);
		for (auto &expr : create_index_info->expressions) {
			properties.always_require_rebind = false;
			expressions.push_back(Bind(expr));
			ErrorData error;
			if (!IsValidIndexExpression(binder, *expressions.back(), error)) {
				error.Throw();
			}
		}
	}
	properties.always_require_rebind = statement_requires_rebind;
	CheckNewKeys(db, expressions, binding);

	auto &get = plan->Cast<LogicalGet>();
	InitCreateIndexInfo(get, *create_index_info);
	get.bind_data.write().Cast<TableScanBindData>().is_create_index = true;

	auto result = make_uniq<LogicalCreateIndex>(std::move(create_index_info), std::move(expressions), table_entry,
	                                            std::move(alter_table_info));
	result->children.push_back(std::move(plan));
	return std::move(result);
}

BindResult IndexBinder::BindExpression(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth, bool root_expression) {
	auto &expr = *expr_ptr;
	const bool legacy_keys = keys && KeysPredateWideDecimals(keys->version);
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::WINDOW:
		return BindResult(BinderException::Unsupported(expr, "window functions are not allowed in index expressions"));
	case ExpressionClass::SUBQUERY:
		return BindResult(BinderException::Unsupported(expr, "cannot use subquery in index expressions"));
	case ExpressionClass::CONSTANT:
		if (legacy_keys && keys->stored) {
			return BindLegacyConstant(expr.Cast<ConstantExpression>());
		}
		break;
	default:
		break;
	}
	// restores the previous state on exit, binding is recursive
	struct IndexKeyScope {
		explicit IndexKeyScope(Binder &binder_p) : binder(binder_p), previous(binder_p.IsBindingIndexKey()) {
			binder.SetBindingIndexKey(true);
		}
		~IndexKeyScope() {
			binder.SetBindingIndexKey(previous);
		}
		Binder &binder;
		bool previous;
	} scope(binder);
	auto result = ExpressionBinder::BindExpression(expr_ptr, depth);
	if (legacy_keys && !result.HasError()) {
		// the casts this node adds are bound now: an enclosing function folds a constant node to its value
		BindLegacyCasts(result.expression);
	}
	return result;
}

BindResult IndexBinder::BindLegacyConstant(ConstantExpression &expr) {
	// those engines bind a literal wider than 38 digits to a DOUBLE, the stored keys hold that value
	return BindResult(make_uniq<BoundConstantExpression>(expr.GetLiteral().ToValue(Decimal::MAX_WIDTH_INT128)));
}

void IndexBinder::BindLegacyCasts(unique_ptr<Expression> &expr) {
	// the node is an explicit cast, the casts of its children are the implicit casts the node added: the children
	// themselves were bound before
	BindLegacyCast(expr);
	ExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<Expression> &child) { BindLegacyCast(child); });
}

void IndexBinder::BindLegacyCast(unique_ptr<Expression> &expr) {
	if (!BoundCastExpression::IsCast(*expr)) {
		return;
	}
	auto &cast = expr->Cast<BoundFunctionExpression>();
	const auto source = BoundCastExpression::SourceType(cast);
	auto &target = BoundCastExpression::TargetType(cast);
	if (!CastsBetweenBignumAndDecimal(context, source, target)) {
		return;
	}
	if (keys->stored && IsBignumDecimalCast(source, target)) {
		// those engines bind the cast to the null cast: a TRY_CAST gives NULL, a CAST raises an error
		if (BoundCastExpression::GetBoundCast(cast).IsNullCast()) {
			return;
		}
		auto child = std::move(BoundCastExpression::ChildMutable(cast));
		expr = BoundCastExpression::Create(std::move(child), target, BoundCastInfo(DefaultCasts::TryVectorNullCast),
		                                   BoundCastExpression::IsTryCast(cast));
		return;
	}
	if (keys->legacy_cast.empty()) {
		keys->legacy_cast =
		    StringUtil::Format("%s casts %s to %s, a cast those engines do not have (a TRY_CAST gives NULL there)",
		                       cast.ToString(), source.ToString(), target.ToString());
	}
}

string IndexBinder::UnsupportedAggregateMessage() {
	return "aggregate functions are not allowed in index expressions";
}

} // namespace duckdb
