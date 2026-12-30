#include "duckdb/parser/peg/transformer/peg_transformer.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace duckdb {

TransformStep TransformStep::Child(TransformInput input) {
	return TransformStep(input, nullptr);
}

TransformStep TransformStep::Complete(arena_ptr<TransformResultValue> result) {
	D_ASSERT(result);
	return TransformStep(nullopt, std::move(result));
}

optional<TransformInput> TransformStep::GetChild() {
	return child;
}

arena_ptr<TransformResultValue> TransformStep::TakeResult() {
	D_ASSERT(!child);
	D_ASSERT(result);
	return std::move(result);
}

TransformInput TransformInput::Unwrap() const {
	if (GetRule()) {
		return *this;
	}
	// choices, present optionals and unnamed single-child groups carry no rule: unwrap to the rule-boundary node
	reference<ParseResult> target(parse_result);
	while (!target.get().GetRule()) {
		auto &node = target.get();
		if (node.type == ParseResultType::CHOICE) {
			target = node.Cast<ChoiceParseResult>().GetResult();
		} else if (node.type == ParseResultType::OPTIONAL && node.Cast<OptionalParseResult>().HasResult()) {
			target = node.Cast<OptionalParseResult>().GetResult();
		} else if (node.type == ParseResultType::LIST && node.Name().empty() &&
		           node.Cast<ListParseResult>().GetChildren().size() == 1) {
			target = node.Cast<ListParseResult>().GetChild(0);
		} else {
			break;
		}
	}
	auto &node = target.get();
	if (!node.GetRule()) {
		string description = ParseResultToString(node.type);
		if (node.type == ParseResultType::OPTIONAL) {
			description = "empty " + description;
		}
		if (!node.Name().empty()) {
			description += " '" + node.Name() + "'";
		}
		throw NotImplementedException("Cannot transform %s parse node: no grammar rule is associated with it",
		                              description);
	}
	return TransformInput(node);
}

GeneratedTransformProcess::GeneratedTransformProcess(PEGTransformer &transformer_p, TransformInput input,
                                                     const TransformFrameOps &info_p)
    : parse_result(input.parse_result), info(info_p), child_results(transformer_p.process_allocator),
      transformer(transformer_p), pending_children(transformer_p.process_allocator) {
	if (!info.initialize || !info.finalize) {
		throw InternalException("Incomplete transformer process for rule '%s'", info.name);
	}
	info.initialize(transformer, *this);
}

void GeneratedTransformProcess::ThrowMissingResult(idx_t slot) const {
	throw InternalException("Missing transformer result for slot %llu in rule '%s'", slot, info.name);
}

void GeneratedTransformProcess::ThrowUnexpectedResultType(idx_t slot) const {
	throw InternalException("Unexpected transformer result type for slot %llu in rule '%s'", slot, info.name);
}

void GeneratedTransformProcess::ReserveChildSlots(idx_t count) {
	child_results.resize(count);
	// a rule pushes at most one child per slot, so the pending list never has to grow either
	pending_children.reserve(count);
}

void GeneratedTransformProcess::SetChildResult(idx_t slot, arena_ptr<TransformResultValue> result) {
	if (slot >= child_results.size()) {
		throw InternalException("Invalid transformer result slot %llu for rule '%s'", slot, info.name);
	}
	if (!result) {
		throw InternalException("Cannot set nullptr transformer result for slot %llu in rule '%s'", slot, info.name);
	}
	if (child_results[slot]) {
		throw InternalException("Duplicate transformer result for slot %llu in rule '%s'", slot, info.name);
	}
	child_results[slot] = std::move(result);
}

void GeneratedTransformProcess::PushChild(TransformInput input, idx_t slot) {
	if (slot >= child_results.size()) {
		throw InternalException("Invalid transformer child slot %llu for rule '%s'", slot, info.name);
	}
	pending_children.push_back({input, slot});
}

TransformStep GeneratedTransformProcess::NextStep() {
	if (!pending_children.empty()) {
		auto child = pending_children.back();
		pending_children.pop_back();
		child_result_slot = child.slot;
		return TransformStep::Child(child.input);
	}
	auto result = info.finalize(transformer, *this);
	if (result) {
		completed = true;
		return TransformStep::Complete(std::move(result));
	}
	if (pending_children.empty()) {
		throw InternalException("Transformer process for rule '%s' returned nullptr without requesting a child",
		                        info.name);
	}
	return NextStep();
}

FinalizeTransformProcess::FinalizeTransformProcess(PEGTransformer &transformer_p, ParseResult &parse_result_p,
                                                   transform_finalize_function_t finalize_p)
    : transformer(transformer_p), parse_result(parse_result_p), finalize(std::move(finalize_p)) {
}

TransformStep FinalizeTransformProcess::Resume(arena_ptr<TransformResultValue> child_result) {
	D_ASSERT(!completed);
	D_ASSERT(!child_result);
	auto result = finalize(transformer, parse_result);
	if (!result) {
		throw InternalException("Transformer for rule '%s' returned a nullptr", parse_result.Name());
	}
	completed = true;
	return TransformStep::Complete(std::move(result));
}

arena_ptr<TransformProcess> CompiledGrammarRule::StartTransform(PEGTransformer &transformer,
                                                                ParseResult &parse_result) const {
	if (!transform_process) {
		throw NotImplementedException("No transform process found for rule '%s'", parse_result.Name());
	}
	auto result = transform_process(transformer, parse_result);
	if (!result) {
		throw InternalException("Transform process factory for rule '%s' returned a nullptr", parse_result.Name());
	}
	return result;
}

TransformStep GeneratedTransformProcess::Resume(arena_ptr<TransformResultValue> child_result) {
	D_ASSERT(!completed);
	D_ASSERT(child_result_slot.IsValid() == bool(child_result));
	if (child_result) {
		SetChildResult(child_result_slot.GetIndex(), std::move(child_result));
		child_result_slot = optional_idx();
	}
	return NextStep();
}

TransformStackFrame::TransformStackFrame(TransformInput input)
    : rule(input.GetRule()), parse_result(input.parse_result) {
}

TransformStack::TransformStack(PEGTransformer &transformer_p) : transformer(transformer_p) {
	frames.reserve(32);
}

TransformStack::~TransformStack() {
	// release the expression depth of frames that remain after an exception
	while (!frames.empty()) {
		PopFrame();
	}
}

void TransformStack::PushFrame(TransformInput input) {
	// inline fast path: in-tree frames always carry a rule
	frames.emplace_back(input.GetRule() ? input : input.Unwrap());
	auto &frame = frames.back();
	frame.process_arena_position = transformer.process_allocator.GetPosition();
	auto weight = transformer.ExpressionDepthWeight(frame.rule, frame.parse_result);
	if (frame.rule->expression_depth == ExpressionDepthKind::CHAIN_PART) {
		weight += JoinChain(frame);
	}
	if (weight) {
		// recorded first: the frame is released (and the weight subtracted) when entering throws
		frame.expression_depth_weight = weight;
		transformer.EnterExpression(weight, transformer.CountsQueryDepth(frame.rule));
	}
}

void TransformStack::PopFrame() {
	const auto process_arena_position = frames.back().process_arena_position;
	if (frames.back().expression_depth_weight) {
		transformer.ExitExpression(frames.back().expression_depth_weight,
		                           transformer.CountsQueryDepth(frames.back().rule));
	}
	frames.pop_back();
	transformer.process_allocator.Rewind(process_arena_position);
}

void TransformStack::InitializeFrame(TransformStackFrame &frame) {
	// PushFrame unwraps every input to a rule-bearing node or throws
	D_ASSERT(frame.rule);
	frame.process = frame.rule->StartTransform(transformer, frame.parse_result);
}

arena_ptr<TransformResultValue> TransformStack::ExecuteFrame(TransformStackFrame &frame) {
	if (!frame.process) {
		InitializeFrame(frame);
	}
	D_ASSERT(frame.process);
	auto step = frame.process->Resume(std::move(frame.child_result));
	auto child = step.GetChild();
	if (!child) {
		return step.TakeResult();
	}
	if (frame.expression_depth_weight || frame.chain_frame.IsValid()) {
		StartChainOperand(frame, child->parse_result);
	}
	PushFrame(*child);
	return nullptr;
}

arena_ptr<TransformResultValue> TransformStack::Execute(TransformInput input) {
	D_ASSERT(frames.empty());
	PushFrame(input);
	while (!frames.empty()) {
		auto result = ExecuteFrame(frames.back());
		if (!result) {
			continue;
		}
		transformer.SetResultLocation(frames.back().parse_result, *result);
		PopFrame();
		if (frames.empty()) {
			return result;
		}
		auto &parent = frames.back();
		D_ASSERT(!parent.child_result);
		parent.child_result = std::move(result);
	}
	throw InternalException("Transformer stack completed without a result");
}

#ifdef DEBUG
string TransformStack::FormatStack() const {
	stringstream result;
	for (idx_t i = 0; i < frames.size(); i++) {
		if (i > 0) {
			result << "\n";
		}
		auto &parse_result = frames[i].parse_result;
		result << "#" << i << " " << parse_result.Name();
		auto offset = parse_result.GetOffset();
		if (offset.IsValid()) {
			result << " offset=" << offset.GetIndex();
		}
	}
	return result.str();
}
#endif

arena_ptr<TransformResultValue> PEGTransformer::TransformInternal(ParseResult &parse_result) {
	TransformStack stack(*this);
	return stack.Execute(TransformInput(parse_result));
}

//! The number of repeated elements directly in a rule's match: the links of an operator chain
static idx_t CountChainLinks(ParseResult &parse_result) {
	switch (parse_result.type) {
	case ParseResultType::REPEAT:
		return parse_result.Cast<RepeatParseResult>().GetChildren().size();
	case ParseResultType::OPTIONAL: {
		auto &optional = parse_result.Cast<OptionalParseResult>();
		return optional.HasResult() ? CountChainLinks(optional.GetResultUnsafe()) : 0;
	}
	case ParseResultType::LIST: {
		idx_t links = 0;
		for (auto &child : parse_result.Cast<ListParseResult>().GetChildren()) {
			auto type = child.get().type;
			if (type == ParseResultType::REPEAT || type == ParseResultType::OPTIONAL) {
				links += CountChainLinks(child.get());
			}
		}
		return links;
	}
	default:
		return 0;
	}
}

//! Whether a match belongs to a rule with a frame of its own. Unnamed groups, Parens and List have none
static bool HasTransform(ParseResult &match) {
	auto rule = match.GetRule();
	return rule && rule->transform_process;
}

//! Calls the callback with every element of a rule's match: its repeated elements and the matches of other rules, also
//! those in groups. This recurses into the parts of one rule only
template <class CALLBACK>
static void VisitElements(ParseResult &match, CALLBACK &&callback) {
	auto visit = [&](ParseResult &child) {
		if (HasTransform(child)) {
			callback(child);
		} else {
			VisitElements(child, callback);
		}
	};
	switch (match.type) {
	case ParseResultType::LIST:
		for (auto &child : match.Cast<ListParseResult>().GetChildren()) {
			visit(child.get());
		}
		break;
	case ParseResultType::CHOICE:
		visit(match.Cast<ChoiceParseResult>().GetResult());
		break;
	case ParseResultType::OPTIONAL: {
		auto &optional = match.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			visit(optional.GetResultUnsafe());
		}
		break;
	}
	case ParseResultType::REPEAT:
		for (auto &child : match.Cast<RepeatParseResult>().GetChildren()) {
			callback(child.get());
		}
		break;
	default:
		break;
	}
}

static void AddChainParts(ParseResult &element, vector<reference<ParseResult>> &parts) {
	if (!HasTransform(element)) {
		VisitElements(element, [&](ParseResult &child) { AddChainParts(child, parts); });
	} else if (element.GetRule()->expression_depth == ExpressionDepthKind::CHAIN_PART) {
		parts.push_back(element);
	}
}

//! The number of elements after the first in all CHAIN_PART rules of a chain
static idx_t CountPartLinks(ParseResult &chain) {
	idx_t links = 0;
	// a row of arrows nests one part in the other, so this does not recurse
	vector<reference<ParseResult>> parts;
	VisitElements(chain, [&](ParseResult &element) { AddChainParts(element, parts); });
	while (!parts.empty()) {
		auto &part = parts.back().get();
		parts.pop_back();
		idx_t elements = 0;
		VisitElements(part, [&](ParseResult &element) {
			elements++;
			AddChainParts(element, parts);
		});
		if (elements > 0) {
			links += elements - 1;
		}
	}
	return links;
}

//! The number of elements after the first in the comma separated list directly in a rule's match
static idx_t CountListLinks(ParseResult &parse_result) {
	if (parse_result.type != ParseResultType::LIST) {
		return 0;
	}
	for (auto &child : parse_result.Cast<ListParseResult>().GetChildren()) {
		if (child.get().type == ParseResultType::LIST) {
			// List(D) <- D (',' D)* ','?
			return CountChainLinks(child.get());
		}
	}
	return 0;
}

//! Which UNION a set operation clause is, 0 for none and otherwise 1 with ALL and BY NAME as further bits
static uint8_t GetUnionKind(ParseResult &parse_result) {
	switch (parse_result.type) {
	case ParseResultType::KEYWORD: {
		auto &keyword = parse_result.Cast<KeywordParseResult>().keyword;
		if (StringUtil::CIEquals(keyword, "UNION")) {
			return 1;
		}
		if (StringUtil::CIEquals(keyword, "ALL")) {
			return 2;
		}
		if (StringUtil::CIEquals(keyword, "NAME")) {
			return 4;
		}
		return 0;
	}
	case ParseResultType::CHOICE:
		return GetUnionKind(parse_result.Cast<ChoiceParseResult>().GetResult());
	case ParseResultType::OPTIONAL: {
		auto &optional = parse_result.Cast<OptionalParseResult>();
		return optional.HasResult() ? GetUnionKind(optional.GetResultUnsafe()) : 0;
	}
	case ParseResultType::LIST: {
		uint8_t kind = 0;
		for (auto &child : parse_result.Cast<ListParseResult>().GetChildren()) {
			kind |= GetUnionKind(child.get());
		}
		return kind;
	}
	default:
		return 0;
	}
}

//! Which UNION a repeated element of a chain of set operations starts with, see GetUnionKind
static uint8_t GetElementUnionKind(ParseResult &element) {
	if (element.type != ParseResultType::LIST) {
		return 0;
	}
	return GetUnionKind(element.Cast<ListParseResult>().GetChild(0));
}

//! Whether a set operation extends the node of the set operation before it, as a UNION that repeats that UNION does
static bool ExtendsUnion(uint8_t union_kind, uint8_t previous_union_kind) {
	return (union_kind & 1) && union_kind == previous_union_kind;
}

//! The number of nodes that a chain of set operations nests. Every repeated element starts with its set operation
//! and a UNION that repeats the UNION before it extends that node
static idx_t CountSetOperationLinks(ParseResult &parse_result) {
	if (parse_result.type != ParseResultType::LIST) {
		return 0;
	}
	idx_t links = 0;
	for (auto &child : parse_result.Cast<ListParseResult>().GetChildren()) {
		reference<ParseResult> repeat = child;
		if (repeat.get().type == ParseResultType::OPTIONAL) {
			auto &optional = repeat.get().Cast<OptionalParseResult>();
			if (!optional.HasResult()) {
				continue;
			}
			repeat = optional.GetResultUnsafe();
		}
		if (repeat.get().type != ParseResultType::REPEAT) {
			continue;
		}
		uint8_t previous_kind = 0;
		for (auto &element : repeat.get().Cast<RepeatParseResult>().GetChildren()) {
			auto kind = GetElementUnionKind(element.get());
			if (!ExtendsUnion(kind, previous_kind)) {
				links++;
			}
			previous_kind = kind;
		}
	}
	return links;
}

idx_t TransformStack::JoinChain(TransformStackFrame &frame) {
	if (frames.size() > 1) {
		auto parent_idx = frames.size() - 2;
		auto &parent = frames[parent_idx];
		switch (parent.rule->expression_depth) {
		case ExpressionDepthKind::LEFT_DEEP_CHAIN:
			frame.chain_frame = parent_idx;
			return 0;
		case ExpressionDepthKind::UNARY_CHAIN:
			// the operators in front of an operand all stay above it
			if (parent.chain_operand_count > 1) {
				frame.chain_frame = parent_idx;
			}
			// this chain does not count the first link
			return 1;
		case ExpressionDepthKind::CHAIN_PART:
			if (parent.chain_frame.IsValid()) {
				frame.chain_frame = parent.chain_frame;
				return 0;
			}
			break;
		default:
			break;
		}
	}
	return CountChainLinks(frame.parse_result);
}

void TransformStack::StartChainOperand(TransformStackFrame &frame, ParseResult &operand) {
	if (frame.chain_frame.IsValid()) {
		// the first link of this part has started with the part itself
		if (frame.chain_operand_count++ > 0) {
			StartChainOperand(frames[frame.chain_frame.GetIndex()], operand);
		}
		return;
	}
	if (!transformer.GivesUpLevels(frame.rule)) {
		return;
	}
	// the first two operands share the innermost node, a later operand starts a node above the one before it
	auto operand_idx = frame.chain_operand_count++;
	bool above_previous_node = operand_idx > 1;
	if (operand_idx > 0 && frame.rule->expression_depth == ExpressionDepthKind::SET_OPERATION_CHAIN) {
		auto union_kind = GetElementUnionKind(operand);
		above_previous_node = above_previous_node && !ExtendsUnion(union_kind, frame.chain_union_kind);
		frame.chain_union_kind = union_kind;
	}
	const bool query_depth = transformer.CountsQueryDepth(frame.rule);
	// a chain of query nodes or table references keeps its last level until its frame is done
	if (above_previous_node && frame.expression_depth_weight > (query_depth ? 1 : 0)) {
		// the node below this operand no longer counts
		frame.expression_depth_weight--;
		transformer.ExitExpression(1, query_depth);
	}
}

idx_t PEGTransformer::ExpressionDepthWeight(optional_ptr<const CompiledGrammarRule> rule, ParseResult &parse_result) {
	idx_t collapsed_weight = parse_result.collapsed_expression_depth ? 1 : 0;
	if (!rule) {
		return collapsed_weight;
	}
	switch (rule->expression_depth) {
	case ExpressionDepthKind::NESTING:
		return collapsed_weight + 1;
	case ExpressionDepthKind::CHAIN:
	case ExpressionDepthKind::QUERY_CHAIN:
		return collapsed_weight + CountChainLinks(parse_result);
	case ExpressionDepthKind::LEFT_DEEP_CHAIN:
		return collapsed_weight + CountChainLinks(parse_result) + CountPartLinks(parse_result);
	case ExpressionDepthKind::UNARY_CHAIN:
		return collapsed_weight + CountPartLinks(parse_result);
	case ExpressionDepthKind::QUERY_LIST:
		return collapsed_weight + CountListLinks(parse_result);
	case ExpressionDepthKind::SET_OPERATION_CHAIN:
		return collapsed_weight + CountSetOperationLinks(parse_result);
	default:
		return collapsed_weight;
	}
}

bool PEGTransformer::CountsQueryDepth(optional_ptr<const CompiledGrammarRule> rule) {
	if (!rule) {
		return false;
	}
	switch (rule->expression_depth) {
	case ExpressionDepthKind::QUERY_CHAIN:
	case ExpressionDepthKind::QUERY_LIST:
	case ExpressionDepthKind::SET_OPERATION_CHAIN:
		return true;
	default:
		return false;
	}
}

bool PEGTransformer::GivesUpLevels(optional_ptr<const CompiledGrammarRule> rule) {
	if (rule && (rule->expression_depth == ExpressionDepthKind::LEFT_DEEP_CHAIN ||
	             rule->expression_depth == ExpressionDepthKind::UNARY_CHAIN)) {
		return true;
	}
	return CountsQueryDepth(rule);
}

void PEGTransformer::EnterExpression(idx_t weight, bool query_depth_p) {
	// the transformer does not recurse, but binding the resulting expressions does - reject them early
	auto &depth = query_depth_p ? query_depth : expression_depth;
	depth += weight;
	if (depth > options.max_expression_depth) {
		throw ParserException("Max expression depth limit of %lld exceeded. Use \"SET max_expression_depth TO x\" to "
		                      "increase the maximum expression depth.",
		                      options.max_expression_depth);
	}
}

void PEGTransformer::ExitExpression(idx_t weight, bool query_depth_p) {
	auto &depth = query_depth_p ? query_depth : expression_depth;
	D_ASSERT(depth >= weight);
	depth -= weight;
}

const CompiledGrammarRule &PEGTransformer::GetRule(PEGRuleId rule_id) const {
	auto rule = grammar.GetRule(rule_id);
	if (!rule) {
		auto rule_name = PEGRuleIdToString(rule_id);
		throw InternalException("No registered data exists for rule '%s'", rule_name ? rule_name : "<runtime rule>");
	}
	return *rule;
}

const CompiledGrammarRule &PEGTransformer::GetRule(const string &rule_name) const {
	auto rule = grammar.GetRule(rule_name);
	if (!rule) {
		throw InternalException("No registered data exists for rule '%s'", rule_name);
	}
	return *rule;
}

void PEGTransformer::SetResultLocation(ParseResult &parse_result, TransformResultValue &result) {
	if (!parse_result.GetOffset().IsValid()) {
		return;
	}
	auto expression_result = TryGetTransformResult<unique_ptr<ParsedExpression>>(result);
	if (expression_result && *expression_result && !(*expression_result)->HasQueryLocation()) {
		SetQueryLocation(**expression_result, parse_result.GetLocation());
		return;
	}
	auto table_ref_result = TryGetTransformResult<unique_ptr<TableRef>>(result);
	if (table_ref_result && *table_ref_result && !(*table_ref_result)->query_location.IsValid()) {
		SetQueryLocation(**table_ref_result, parse_result.GetLocation());
	}
}

void PEGTransformer::ParamTypeCheck(PreparedParamType last_type, PreparedParamType new_type) {
	// Mixing positional/auto-increment and named parameters is not supported
	if (last_type == PreparedParamType::INVALID) {
		return;
	}
	if (last_type == PreparedParamType::NAMED) {
		if (new_type != PreparedParamType::NAMED) {
			throw NotImplementedException("Mixing named and positional parameters is not supported yet");
		}
	}
	if (last_type != PreparedParamType::NAMED) {
		if (new_type == PreparedParamType::NAMED) {
			throw NotImplementedException("Mixing named and positional parameters is not supported yet");
		}
	}
}

bool PEGTransformer::GetParam(const Identifier &identifier, idx_t &index, PreparedParamType type) {
	ParamTypeCheck(last_param_type, type);
	auto entry = named_parameter_map.find(identifier);
	if (entry == named_parameter_map.end()) {
		return false;
	}
	index = entry->second;
	return true;
}

void PEGTransformer::SetParam(const Identifier &identifier, idx_t index, PreparedParamType type) {
	ParamTypeCheck(last_param_type, type);
	last_param_type = type;
	D_ASSERT(!named_parameter_map.count(identifier));
	named_parameter_map[identifier] = index;
}

void PEGTransformer::ClearParameters() {
	prepared_statement_parameter_index = 0;
	last_param_type = PreparedParamType::INVALID;
	named_parameter_map.clear();
	has_anonymous_parameters = false;
}

void PEGTransformer::Clear() {
	ClearParameters();
	pivot_entries.clear();
	stored_cte_map.clear();
	window_clauses.clear();
}

idx_t PEGTransformer::ParamCount() const {
	return prepared_statement_parameter_index;
}

void PEGTransformer::SetParamCount(idx_t new_count) {
	prepared_statement_parameter_index = new_count;
}

unique_ptr<SQLStatement> PEGTransformer::GenerateCreateEnumStmt(unique_ptr<CreatePivotEntry> entry) {
	auto result = make_uniq<CreateStatement>();
	auto info = make_uniq<CreateTypeInfo>();
	info->temporary = true;
	info->internal = false;
	info->SetQualifiedName(QualifiedName(Identifier(std::move(entry->enum_name))));
	info->on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;

	// generate the query that will result in the enum creation
	unique_ptr<QueryNode> subselect;
	if (!entry->subquery) {
		auto select_node = std::move(entry->base);
		auto columnref = entry->column->Copy();
		auto cast = make_uniq<CastExpression>(LogicalType::VARCHAR, std::move(columnref));
		select_node->select_list.push_back(std::move(cast));

		auto is_not_null =
		    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, std::move(entry->column));
		select_node->where_clause = std::move(is_not_null);

		// each enclosing WITH clause gets its own scope, so its CTEs and macros bind as they do in the statement
		auto &cte_scopes = entry->cte_scopes;
		if (!cte_scopes.empty()) {
			select_node->cte_map = std::move(cte_scopes.back());
			cte_scopes.pop_back();
		}
		while (!cte_scopes.empty()) {
			auto inner = make_uniq<SelectStatement>();
			inner->node = std::move(select_node);
			select_node = make_uniq<SelectNode>();
			select_node->select_list.push_back(make_uniq<StarExpression>());
			select_node->from_table = make_uniq<SubqueryRef>(std::move(inner));
			select_node->cte_map = std::move(cte_scopes.back());
			cte_scopes.pop_back();
		}

		// order by the column
		select_node->modifiers.push_back(make_uniq<DistinctModifier>());
		auto modifier = make_uniq<OrderModifier>();
		modifier->orders.emplace_back(OrderType::ASCENDING, OrderByNullType::ORDER_DEFAULT,
		                              ConstantExpression::Integer(1));
		select_node->modifiers.push_back(std::move(modifier));
		subselect = std::move(select_node);
	} else {
		subselect = std::move(entry->subquery);
	}

	auto select = make_uniq<SelectStatement>();
	select->node = std::move(subselect);
	info->query = std::move(select);
	info->type = LogicalType::INVALID;

	result->info = std::move(info);
	return std::move(result);
}

unique_ptr<SQLStatement> PEGTransformer::CreatePivotStatement(unique_ptr<SQLStatement> statement) {
	auto result = make_uniq<MultiStatement>();
	for (auto &pivot : pivot_entries) {
		if (pivot->has_parameters) {
			throw ParserException(
			    "PIVOT statements with pivot elements extracted from the data cannot have parameters in their source.\n"
			    "In order to use parameters the PIVOT values must be manually specified, e.g.:\n"
			    "PIVOT ... ON %s IN (val1, val2, ...)",
			    pivot->column->ToString());
		}
		auto enum_stmt = GenerateCreateEnumStmt(std::move(pivot));
		enum_stmt->query = enum_stmt->ToString();
		result->statements.push_back(std::move(enum_stmt));
	}
	result->stmt_location = statement->stmt_location;
	statement->query = statement->ToString();
	result->statements.push_back(std::move(statement));
	return std::move(result);
}

void PEGTransformer::PivotEntryCheck(const string &type) {
	if (!pivot_entries.empty()) {
		throw ParserException(
		    "PIVOT statements with pivot elements extracted from the data cannot be used in %ss.\nIn order to use "
		    "PIVOT in a %s the PIVOT values must be manually specified, e.g.:\nPIVOT ... ON %s IN (val1, val2, ...)",
		    type, type, pivot_entries[0]->column->ToString());
	}
}

vector<CommonTableExpressionMap> PEGTransformer::ExtractCTEScopes() {
	vector<CommonTableExpressionMap> result;
	for (auto &scope : stored_cte_map) {
		if (!scope.get().Empty()) {
			result.push_back(scope.get().Copy());
		}
	}
	return result;
}

bool PEGTransformer::IsWindowFrameDefault(WindowBoundary start, WindowBoundary end) {
	bool start_is_default = (start == WindowBoundary::UNBOUNDED_PRECEDING);
	bool end_is_default = (end == WindowBoundary::CURRENT_ROW_RANGE);
	return start_is_default && end_is_default;
}

unique_ptr<WindowExpression> PEGTransformer::GetWindowClause(const Identifier &window_name) {
	if (window_clauses.empty()) {
		throw ParserException("window %s does not exist", window_name);
	}
	auto &current_windows = window_clauses.back();
	auto it = current_windows.find(window_name);
	if (it == current_windows.end()) {
		throw ParserException("window %s does not exist", window_name);
	}
	return unique_ptr_cast<ParsedExpression, WindowExpression>(it->second->Copy());
}

void PEGTransformer::SetQueryLocation(ParsedExpression &expr, QueryLocation query_location) {
	expr.SetQueryLocation(query_location);
}

void PEGTransformer::SetQueryLocation(TableRef &ref, QueryLocation query_location) {
	ref.query_location = query_location;
}

} // namespace duckdb
