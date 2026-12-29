#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/function/table_function_input.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "json_functions.hpp"
#include "json_scan.hpp"
#include "json_schema_inference.hpp"
#include "duckdb/function/table_function_input.hpp"

namespace duckdb {

//! Bind data of read_single_json_file - the regular JSON scan data plus the single file that is read
struct ReadSingleJSONFileData : public JSONScanData {
	OpenFileInfo file;
	//! The files that were sampled as GeoJSON, in a scan of records that has no column for the key "features"
	unordered_set<string> geojson_files;

	//! The schema is read from the file during binding
	bool SupportStatementCache() const override {
		return false;
	}

	//! Hand over the reader that detected the schema during the bind, if it has not been claimed yet
	shared_ptr<JSONReader> TakeBindReader() const {
		lock_guard<mutex> guard(bind_reader_lock);
		return std::move(bind_reader);
	}

	void SetBindReader(shared_ptr<JSONReader> reader) {
		lock_guard<mutex> guard(bind_reader_lock);
		bind_reader = std::move(reader);
	}

private:
	mutable mutex bind_reader_lock;
	//! The reader that read this file while detecting the schema - the scan continues with it, so that files that
	//! can only be read once (e.g. /dev/stdin) do not need to be opened again
	mutable shared_ptr<JSONReader> bind_reader;
};

struct ReadSingleJSONFileGlobalState : public GlobalTableFunctionState {
public:
	ReadSingleJSONFileGlobalState(ClientContext &context, const ReadSingleJSONFileData &json_data)
	    : state(context, json_data, 1), reader(json_data.TakeBindReader()) {
		if (reader) {
			// continue with the reader that detected the schema - it has already read (part of) the file
			reader->Reset();
		} else {
			reader = make_shared_ptr<JSONReader>(context, json_data.options, json_data.file);
		}
		reader->scanning = true;
	}

public:
	idx_t MaxThreads() const override {
		if (!state.enable_parallel_scans) {
			return 1;
		}
		return state.json_data.max_threads.IsValid() ? state.json_data.max_threads.GetIndex() : idx_t(MAX_THREADS);
	}

public:
	JSONScanGlobalState state;
	shared_ptr<JSONReader> reader;
	//! Assigning the next part of the file to a thread is done single-threadedly
	mutex lock;
};

struct ReadSingleJSONFileLocalState : public LocalTableFunctionState {
public:
	ReadSingleJSONFileLocalState(ClientContext &context, JSONScanGlobalState &gstate) : state(context, gstate) {
		// the transform options are thread-local
		state.transform_options = gstate.transform_options;
	}

public:
	JSONScanLocalState state;
	//! Whether we have a part of the file assigned to us that we still need to read
	bool scan_initialized = false;
	//! Whether our caller claims the batches we read - see table_function_claim_batch_t
	bool claimed_externally = false;
};

static unique_ptr<FunctionData> ReadSingleJSONFileBind(ClientContext &context, TableFunctionBindInput &input,
                                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &file_input = TableFunctionFileBindInput::Get(input);
	auto result = make_uniq<ReadSingleJSONFileData>();
	auto &options = result->options;
	if (input.info) {
		auto &scan_info = input.info->Cast<JSONScanInfo>();
		options.type = scan_info.type;
		options.format = scan_info.format;
		options.record_type = scan_info.record_type;
		options.auto_detect = scan_info.auto_detect;
		if (scan_info.type == JSONScanType::READ_JSON_OBJECTS) {
			// read_json_objects always emits a single JSON column called "json"
			options.sql_type_list.push_back(LogicalType::JSON());
			options.name_list.emplace_back("json");
		}
	}
	for (auto &kv : input.named_parameters) {
		if (JSONScan::ParseOption(context, kv.first, kv.second, options)) {
			continue;
		}
		throw NotImplementedException("Unimplemented option %s", kv.first);
	}
	if (options.auto_detect_specified && !options.auto_detect && !options.format_specified) {
		// auto-detection was explicitly turned off - we do not detect the format either
		options.format = JSONFormat::NEWLINE_DELIMITED;
	}
	if (input.inputs[0].IsNull()) {
		throw BinderException("read_single_json_file requires a non-NULL file name");
	}
	if (file_input.expected_bind_data && file_input.HasExpectedSchema()) {
		// the schema of the scan was already determined - read this file exactly the way it was determined, so that
		// every file of the scan produces the same columns from the same JSON keys
		auto &source = file_input.expected_bind_data->Cast<ReadSingleJSONFileData>();
		result->file = TableFunctionFileBindInput::GetFile(input);
		result->options.record_type = source.options.record_type;
		// the whole scan is read as GeoJSON, or this file is one of those that are read as GeoJSON on their own
		result->options.geojson = source.options.geojson.value_or(false) ||
		                          source.geojson_files.find(result->file.path) != source.geojson_files.end();
		result->options.auto_detect = false;
		result->options.name_list = *file_input.expected_names;
		result->options.sql_type_list = *file_input.expected_types;
		result->key_names = source.key_names;
		result->feature_columns = source.feature_columns;
		// the date/timestamp formats that auto-detection settled on are part of how the scan is read
		result->date_format_map = make_uniq<DateFormatMap>(*source.date_format_map);
		JSONScan::FinalizeBind(*result, result->options.name_list);
		names = result->options.name_list;
		return_types = result->options.sql_type_list;
		return std::move(result);
	}
	if (file_input.HasExpectedSchema()) {
		// the schema is known but not how it was determined (COPY takes its columns from the target table) - read
		// this file using those columns
		options.name_list = *file_input.expected_names;
		options.sql_type_list = *file_input.expected_types;
	}
	result->file = TableFunctionFileBindInput::GetFile(input);

	// keep the detected structure around - it is used to combine the schema of this file with that of other files
	// when this function is wrapped into a multi-file function. This is only needed when the columns are not known
	result->keep_structure = options.name_list.empty();

	SimpleMultiFileList file_list(vector<OpenFileInfo> {result->file});
	vector<shared_ptr<JSONReader>> sampled_readers;
	JSONScan::BindSchema(context, *result, file_list, sampled_readers, return_types, names);
	JSONScan::FinalizeBind(*result, names);
	if (!sampled_readers.empty() && sampled_readers[0]) {
		// keep the reader that detected the schema around - the scan continues with it
		result->SetBindReader(std::move(sampled_readers[0]));
	}
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> ReadSingleJSONFileInitGlobal(ClientContext &context,
                                                                         TableFunctionInitInput &input) {
	auto &json_data = input.bind_data->Cast<ReadSingleJSONFileData>();
	auto result = make_uniq<ReadSingleJSONFileGlobalState>(context, json_data);
	auto &gstate = result->state;

	// perform projection pushdown - the JSON reader extracts columns by name, so we only need the projected names
	for (idx_t col_idx = 0; col_idx < input.column_indexes.size(); col_idx++) {
		auto &column_index = input.column_indexes[col_idx];
		const auto col_id = column_index.GetPrimaryIndex();
		if (IsVirtualColumn(col_id)) {
			continue;
		}
		gstate.names.push_back(json_data.key_names[col_id]);
		gstate.column_ids.push_back(col_idx);
		gstate.column_indices.push_back(column_index);
		if (!json_data.feature_columns.empty()) {
			gstate.feature_columns.push_back(json_data.feature_columns[col_id]);
		}
	}
	if (gstate.names.size() < json_data.key_names.size()) {
		// if we don't need all columns present in the file we don't error on unseen columns
		gstate.transform_options.error_unknown_key = false;
	}
	if (gstate.enable_parallel_scans) {
		// if we are doing parallel scans we need to open the file here
		result->reader->Initialize(gstate.allocator, gstate.buffer_capacity);
	}
	return std::move(result);
}

static unique_ptr<LocalTableFunctionState> ReadSingleJSONFileInitLocal(ExecutionContext &context,
                                                                       TableFunctionInitInput &input,
                                                                       GlobalTableFunctionState *global_state) {
	auto &gstate = global_state->Cast<ReadSingleJSONFileGlobalState>();
	return make_uniq<ReadSingleJSONFileLocalState>(context.client, gstate.state);
}

//! Assign the next batch to this thread - the JSON reader hands out one buffer at a time
static bool ReadSingleJSONFileClaimBatch(ClientContext &context, TableFunctionInput &input) {
	auto &gstate = input.global_state->Cast<ReadSingleJSONFileGlobalState>();
	auto &lstate = input.local_state->Cast<ReadSingleJSONFileLocalState>();
	// our caller hands out the parts of the file, so we must not claim the next one ourselves
	lstate.claimed_externally = true;

	lock_guard<mutex> guard(gstate.lock);
	lstate.state.GetScanState().ResetForNextBuffer();
	if (!lstate.state.TryInitializeScan(gstate.state, *gstate.reader)) {
		return false;
	}
	lstate.scan_initialized = true;
	return true;
}

//! Release the batch this thread was reading - this also reports any errors that were found in it
static void ReadSingleJSONFileFinishBatch(ClientContext &context, TableFunctionInput &input) {
	auto &lstate = input.local_state->Cast<ReadSingleJSONFileLocalState>();
	lstate.state.GetScanState().ResetForNextBuffer();
	lstate.scan_initialized = false;
}

static void ReadSingleJSONFileFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &gstate = input.global_state->Cast<ReadSingleJSONFileGlobalState>();
	auto &lstate = input.local_state->Cast<ReadSingleJSONFileLocalState>();
	auto &reader = *gstate.reader;

	while (true) {
		if (!lstate.scan_initialized) {
			if (lstate.claimed_externally) {
				// the next part of the file is claimed by our caller
				return;
			}
			lock_guard<mutex> guard(gstate.lock);
			lstate.state.GetScanState().ResetForNextBuffer();
			if (!lstate.state.TryInitializeScan(gstate.state, reader)) {
				// there is nothing left for us to read in this file
				return;
			}
			lstate.scan_initialized = true;
		}
		switch (gstate.state.json_data.options.type) {
		case JSONScanType::READ_JSON:
			ReadJSONFunction(context, reader, gstate.state, lstate.state, output);
			break;
		case JSONScanType::READ_JSON_OBJECTS:
			ReadJSONObjectsFunction(context, reader, gstate.state, lstate.state, output);
			break;
		default:
			throw InternalException("Unsupported scan type for read_single_json_file");
		}
		reader.CountBytesScanned();
		if (output.size() != 0) {
			return;
		}
		// we have exhausted the part of the file that was assigned to us - try to grab the next part
		lstate.scan_initialized = false;
	}
}

//! Whether the scan reads records and none of its keys is "features". Such a scan has no column that could take the
//! Features of a FeatureCollection that is read as an object
static bool ReadsRecordsWithoutFeaturesKey(const JSONScanData &json_data) {
	if (json_data.options.record_type != JSONRecordType::RECORDS) {
		return false;
	}
	for (auto &key : json_data.key_names) {
		if (json_data.options.case_insensitive_keys ? StringUtil::CIEquals(key, "features") : key == "features") {
			return false;
		}
	}
	return true;
}

//! The options that read a sampled file as GeoJSON or not, the way the scan reads the file
static JSONReaderOptions ReadOptions(const ReadSingleJSONFileData &file_data, const bool geojson) {
	auto options = file_data.options;
	options.geojson = geojson;
	if (file_data.record_type_auto_detected) {
		options.record_type = JSONRecordType::AUTO_DETECT;
	}
	return options;
}

//! Detects the structure of a sampled file again, read as GeoJSON or not, the way the scan reads the file
static unique_ptr<JSONStructureNode> DetectStructureAs(ClientContext &context, const ReadSingleJSONFileData &file_data,
                                                       const bool geojson, bool &sample_truncated) {
	JSONScanData sample_data;
	sample_data.options = ReadOptions(file_data, geojson);
	sample_data.InitializeFormats();
	const vector<OpenFileInfo> files {file_data.file};
	vector<shared_ptr<JSONReader>> sampled_readers;
	auto structure = JSONScan::DetectStructure(context, sample_data, files, sampled_readers);
	sample_truncated = sample_data.sample_truncated;
	return structure;
}

//! What a scan needs to extend its types by the structure of its files as it reads them
struct ReadStructure {
	ClientContext &context;
	//! The scan, whose options and formats read the files
	const JSONScanData &scan;
	//! Whether a sample of the structure ended before its file did
	bool truncated = false;
	//! The files that were sampled again
	vector<reference<const ReadSingleJSONFileData>> sampled_again;
	//! The parsed types for which the detection gives another type, inside the types that lead from a value of the
	//! scan to their places
	LogicalType parsed_types;
	//! Whether each of these types reads the samples at its place, which is known once the samples were read again
	vector<bool> reads_samples;
	//! How many of these types a walk over the types of the scan has met
	idx_t met = 0;
};

//! Whether a STRUCT of the type has two fields whose names differ in case only
static bool HasDuplicateFieldNames(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::STRUCT: {
		case_insensitive_set_t names;
		for (auto &child : StructType::GetChildTypes(type)) {
			if (!names.insert(child.first.GetIdentifierName()).second || HasDuplicateFieldNames(child.second)) {
				return true;
			}
		}
		return false;
	}
	case LogicalTypeId::LIST:
		return HasDuplicateFieldNames(ListType::GetChildType(type));
	case LogicalTypeId::MAP:
		return HasDuplicateFieldNames(MapType::ValueType(type));
	default:
		return false;
	}
}

//! The type that the detection gives a node of the structure
static LogicalType DetectedType(const ReadStructure &read, const JSONStructureNode &node, const idx_t depth) {
	auto &options = read.scan.options;
	auto type =
	    JSONStructure::StructureToType(read.context, node, options.max_depth, options.field_appearance_threshold,
	                                   options.map_inference_threshold, depth);
	if (read.truncated) {
		type = ExpressionBinder::ExchangeType(type, LogicalTypeId::SQLNULL, LogicalType::VARCHAR);
	}
	// such a STRUCT cannot be read, and JSON keeps its values
	return HasDuplicateFieldNames(type) ? LogicalType::JSON() : type;
}

//! The order in which the types of numbers read each other's values, and 0 for a type that is no such type
static idx_t NumberRank(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BIGINT:
		return 1;
	case LogicalTypeId::HUGEINT:
		return 2;
	case LogicalTypeId::DOUBLE:
		return 3;
	default:
		return 0;
	}
}

//! Whether the type parses its values from text or from a GeoJSON geometry, so that it reads a value or rejects it
static bool IsParsedType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::UUID:
	case LogicalTypeId::GEOMETRY:
		return true;
	default:
		return false;
	}
}

//! Extends a type of the scan so that it also takes what the node holds. The type keeps its shape, so a type that
//! takes any value stays, a MAP stays a MAP, and a STRUCT keeps its fields and gets the members that it lacks.
//! The first walk also gives the parsed types that it keeps for now, inside the part of the type that leads to them
static LogicalType ExtendType(ReadStructure &read, const LogicalType &type, const JSONStructureNode &node,
                              const idx_t depth, LogicalType &parsed_types) {
	if (type.IsJSONType() || type.id() == LogicalTypeId::VARCHAR || node.descriptions.empty()) {
		return type;
	}
	if (node.descriptions.size() == 1) {
		auto &description = node.descriptions[0];
		if (description.type == LogicalTypeId::SQLNULL) {
			return type;
		}
		if (description.type == LogicalTypeId::LIST && type.id() == LogicalTypeId::LIST) {
			LogicalType parsed_child;
			auto child =
			    ExtendType(read, ListType::GetChildType(type), description.children[0], depth + 1, parsed_child);
			if (parsed_child.id() != LogicalTypeId::INVALID) {
				parsed_types = LogicalType::LIST(std::move(parsed_child));
			}
			return LogicalType::LIST(std::move(child));
		}
		if (description.type == LogicalTypeId::STRUCT && type.id() == LogicalTypeId::MAP) {
			auto values = JSONStructureNode::EmptyLike(node);
			for (auto &member : description.children) {
				JSONStructure::MergeNodes(values, member);
			}
			LogicalType parsed_value;
			auto value = ExtendType(read, MapType::ValueType(type), values, depth + 1, parsed_value);
			if (parsed_value.id() != LogicalTypeId::INVALID) {
				parsed_types = LogicalType::MAP(MapType::KeyType(type), std::move(parsed_value));
			}
			return LogicalType::MAP(MapType::KeyType(type), std::move(value));
		}
		if (description.type == LogicalTypeId::STRUCT && type.id() == LogicalTypeId::STRUCT) {
			child_list_t<LogicalType> fields;
			child_list_t<LogicalType> parsed_fields;
			fields.reserve(StructType::GetChildCount(type));
			case_insensitive_set_t names;
			vector<bool> is_field(description.children.size(), false);
			for (auto &field : StructType::GetChildTypes(type)) {
				auto name = field.first.GetIdentifierName();
				auto field_type = field.second;
				auto member = description.key_map.find(JSONKey {name.c_str(), name.size()});
				if (member != description.key_map.end()) {
					is_field[member->second] = true;
					LogicalType parsed_field;
					field_type =
					    ExtendType(read, field_type, description.children[member->second], depth + 1, parsed_field);
					if (parsed_field.id() != LogicalTypeId::INVALID) {
						parsed_fields.emplace_back(field.first, std::move(parsed_field));
					}
				}
				names.insert(name);
				fields.emplace_back(field.first, std::move(field_type));
			}
			for (idx_t i = 0; i < description.children.size(); i++) {
				auto &member = description.children[i];
				// a member whose name differs from that of a field in case only cannot be a field
				if (!is_field[i] && names.insert(*member.key).second) {
					fields.emplace_back(*member.key, DetectedType(read, member, depth + 1));
				}
			}
			if (!parsed_fields.empty()) {
				parsed_types = LogicalType::STRUCT(std::move(parsed_fields));
			}
			return LogicalType::STRUCT(std::move(fields));
		}
	}
	auto detected_type = DetectedType(read, node, depth);
	if (type.id() == LogicalTypeId::SQLNULL || detected_type == type) {
		return detected_type;
	}
	// a wider type of numbers reads the numbers of a narrower one
	auto detected_rank = NumberRank(detected_type);
	if (detected_rank != 0 && detected_rank < NumberRank(type)) {
		return type;
	}
	if (IsParsedType(type)) {
		// a parsed type stays where it reads the samples, which a second walk knows
		if (read.reads_samples.empty()) {
			parsed_types = type;
			read.met++;
			return type;
		}
		if (read.reads_samples[read.met++]) {
			return type;
		}
	}
	// the two types take different values, and JSON takes them all
	return LogicalType::JSON();
}

//! Reads the samples of the files that were sampled again once more, to find the parsed types that read them
static void ReadSamples(ReadStructure &read) {
	auto &scan_options = read.scan.options;
	JSONTransformOptions transform_options(true, false, false, false);
	transform_options.key_match =
	    scan_options.case_insensitive_keys ? JSONKeyMatch::CASE_INSENSITIVE : JSONKeyMatch::EXACT;
	transform_options.date_format_map = read.scan.date_format_map.get();
	transform_options.delay_error = true;
	auto &reads = read.reads_samples;
	reads.assign(read.met, true);
	auto &allocator = BufferAllocator::Get(read.context);
	for (auto &file_data : read.sampled_again) {
		auto options = ReadOptions(file_data.get(), scan_options.geojson.value_or(false));
		const auto buffer_capacity = options.maximum_object_size * 2;
		JSONReader reader(read.context, options, file_data.get().file);
		JSONReaderScanState scan_state(read.context, allocator, buffer_capacity);
		reader.Initialize(allocator, buffer_capacity);
		reader.InitializeScan(scan_state, JSONFileReadType::SCAN_ENTIRE_FILE);
		auto remaining = options.sample_size;
		// the read ends with the sample, or when no type is left that reads what was read
		while (remaining != 0 && std::find(reads.begin(), reads.end(), true) != reads.end()) {
			const auto count = MinValue<idx_t>(reader.Scan(scan_state), remaining);
			if (count == 0) {
				break;
			}
			remaining -= count;
			JSONTransform::TryLeafTypes(scan_state.values, scan_state.allocator.GetYYAlc(), count, read.parsed_types,
			                            transform_options, reads);
		}
		scan_state.ClearBufferHandle();
	}
}

//! The types of the columns of a scan, each extended by the node that holds the values of its column
static vector<LogicalType> ExtendedTypes(ReadStructure &read, const vector<LogicalType> &return_types,
                                         const vector<optional_ptr<const JSONStructureNode>> &column_nodes) {
	const bool records = read.scan.options.record_type != JSONRecordType::VALUES;
	auto types = return_types;
	child_list_t<LogicalType> parsed_columns;
	read.met = 0;
	for (idx_t i = 0; i < types.size(); i++) {
		if (!column_nodes[i]) {
			continue;
		}
		LogicalType parsed_column;
		types[i] = ExtendType(read, types[i], *column_nodes[i], records ? 1 : 0, parsed_column);
		if (parsed_column.id() == LogicalTypeId::INVALID) {
			continue;
		}
		if (records) {
			// a record holds the value of a column under the key of the column
			parsed_columns.emplace_back(Identifier(read.scan.key_names[i]), std::move(parsed_column));
		} else {
			read.parsed_types = std::move(parsed_column);
		}
	}
	if (!parsed_columns.empty()) {
		read.parsed_types = LogicalType::STRUCT(std::move(parsed_columns));
	}
	return types;
}

//! Extends the columns of a scan by the structure of its files as the scan reads them
static void ExtendColumns(ReadStructure &read, const JSONStructureNode &structure, JSONScanData &result,
                          vector<LogicalType> &return_types, vector<Identifier> &names) {
	vector<optional_ptr<const JSONStructureNode>> column_nodes(return_types.size());
	vector<reference<const JSONStructureNode>> new_members;
	if (result.options.record_type == JSONRecordType::VALUES) {
		column_nodes[0] = structure;
	} else {
		// the members of a record are the columns, and a value that is no object gives none
		optional_ptr<const JSONStructureDescription> object;
		for (auto &description : structure.descriptions) {
			if (description.type == LogicalTypeId::STRUCT) {
				object = description;
			}
		}
		if (!object) {
			return;
		}
		auto &record = *object;
		vector<bool> is_column(record.children.size(), false);
		for (idx_t i = 0; i < return_types.size(); i++) {
			auto &key = result.key_names[i];
			auto member = record.key_map.find(JSONKey {key.c_str(), key.size()});
			if (member != record.key_map.end()) {
				is_column[member->second] = true;
				column_nodes[i] = record.children[member->second];
			}
		}
		for (idx_t i = 0; i < record.children.size(); i++) {
			if (!is_column[i]) {
				new_members.push_back(record.children[i]);
			}
		}
	}
	auto types = ExtendedTypes(read, return_types, column_nodes);
	if (read.met != 0) {
		ReadSamples(read);
		types = ExtendedTypes(read, return_types, column_nodes);
		D_ASSERT(read.met == read.reads_samples.size());
	}
	return_types = std::move(types);
	for (auto &new_member : new_members) {
		auto &member = new_member.get();
		names.emplace_back(*member.key);
		return_types.push_back(DetectedType(read, member, 1));
		result.key_names.push_back(*member.key);
	}
}

//! Combine the schemas of several JSON files by merging the structures that were detected for them - this gives the
//! same schema as running the auto-detection over all of the files at once
static unique_ptr<FunctionData> ReadSingleJSONFileCombineSchema(ClientContext &context,
                                                                TableFunctionCombineSchemaInput &input,
                                                                vector<LogicalType> &return_types,
                                                                vector<Identifier> &names) {
	if (input.bind_data.empty()) {
		return nullptr;
	}
	auto &first_file = input.bind_data[0].get().Cast<ReadSingleJSONFileData>();
	const bool scan_geojson = first_file.options.geojson.value_or(false);
	JSONStructureNode merged(first_file.options.case_insensitive_keys);
	bool any_sample_truncated = false;
	bool sampled_both_ways = false;
	unordered_set<string> geojson_files;
	for (auto &bind_data : input.bind_data) {
		auto &json_data = bind_data.get().Cast<ReadSingleJSONFileData>();
		if (!json_data.structure) {
			// the schema of this file was not auto-detected - fall back to combining the types
			return nullptr;
		}
		any_sample_truncated = any_sample_truncated || json_data.sample_truncated;
		JSONStructure::MergeNodes(merged, *json_data.structure);
		if (json_data.options.geojson.value_or(false)) {
			geojson_files.insert(json_data.file.path);
		}
		sampled_both_ways = sampled_both_ways || json_data.options.geojson.value_or(false) != scan_geojson;
	}
	// the result describes how every file of the scan is read - it is the bind the auto-detection would have
	// produced if it had run over all of the sampled files at once
	auto result = make_uniq<ReadSingleJSONFileData>();
	result->options = first_file.options;
	if (first_file.record_type_auto_detected) {
		// the record type is re-detected on the combined structure
		result->options.record_type = JSONRecordType::AUTO_DETECT;
	}
	// the date/timestamp formats that were settled on while detecting the structure are carried over
	result->date_format_map = make_uniq<DateFormatMap>(*first_file.date_format_map);
	// the merged structure describes the schema of the scan by itself
	return_types.clear();
	names.clear();
	JSONScan::StructureToColumns(context, result->options, merged, result->feature_columns, return_types, names,
	                             any_sample_truncated);

	// the JSON reader looks columns up by their exact key, so the keys are kept before the column names that are
	// duplicates for us (e.g. "id" and "Id") are renamed
	result->key_names = IdentifiersToStrings(names);
	if (ReadsRecordsWithoutFeaturesKey(*result)) {
		// only then are the files that were sampled as GeoJSON read as GeoJSON on their own
		result->geojson_files = std::move(geojson_files);
	} else if (sampled_both_ways && result->options.record_type != JSONRecordType::FEATURES) {
		// Every file is read like the first one, so a file that was sampled the other way is sampled again that way
		JSONStructureNode read_structure(first_file.options.case_insensitive_keys);
		ReadStructure read {context, *result};
		auto &fs = FileSystem::GetFileSystem(context);
		for (auto &bind_data : input.bind_data) {
			auto &json_data = bind_data.get().Cast<ReadSingleJSONFileData>();
			if (json_data.options.geojson.value_or(false) == scan_geojson) {
				JSONStructure::MergeNodes(read_structure, *json_data.structure);
				read.truncated = read.truncated || json_data.sample_truncated;
				continue;
			}
			// a pipe can be read only once
			if (fs.IsPipe(json_data.file.path)) {
				continue;
			}
			bool sample_truncated = false;
			auto structure = DetectStructureAs(context, json_data, scan_geojson, sample_truncated);
			JSONStructure::MergeNodes(read_structure, *structure);
			read.truncated = read.truncated || sample_truncated;
			read.sampled_again.push_back(json_data);
		}
		if (!read.sampled_again.empty()) {
			ExtendColumns(read, read_structure, *result, return_types, names);
		}
	}
	JSONScan::DeduplicateColumnNames(names);
	result->options.name_list = names;
	result->options.sql_type_list = return_types;
	result->options.auto_detect = false;
	JSONScan::FinalizeBind(*result, names);
	return std::move(result);
}

static double ReadSingleJSONFileProgress(ClientContext &context, const FunctionData *bind_data,
                                         const GlobalTableFunctionState *global_state) {
	if (!global_state) {
		return 0;
	}
	return global_state->Cast<ReadSingleJSONFileGlobalState>().reader->GetProgress();
}

static unique_ptr<NodeStatistics> ReadSingleJSONFileCardinality(ClientContext &context, const FunctionData *bind_data) {
	auto &json_data = bind_data->Cast<ReadSingleJSONFileData>();
	idx_t per_file_cardinality = 42;
	if (json_data.estimated_cardinality_per_file.IsValid()) {
		per_file_cardinality = json_data.estimated_cardinality_per_file.GetIndex();
	}
	return make_uniq<NodeStatistics>(per_file_cardinality);
}

//! The bytes scanned are drained, so each is reported once - the profiler sums what every thread reports
static void ReadSingleJSONFileGetMetrics(TableFunctionGetMetricsInput &input) {
	if (!input.global_state) {
		return;
	}
	auto &gstate = input.global_state->Cast<ReadSingleJSONFileGlobalState>();
	if (gstate.reader) {
		input.operator_metrics.bytes_scanned += gstate.reader->bytes_scanned_unreported.exchange(0);
	}
}

TableFunction JSONFunctions::GetReadSingleJSONFileTableFunction(shared_ptr<JSONScanInfo> function_info) {
	const auto scan_type = function_info->type;
	TableFunction table_function(
	    "read_single_json_file", FunctionSignature().AddPositionalOnly("file", LogicalType::ANY),
	    ReadSingleJSONFileFunction, ReadSingleJSONFileBind, ReadSingleJSONFileInitGlobal, ReadSingleJSONFileInitLocal);
	JSONScan::TableFunctionDefaults(table_function);
	if (scan_type != JSONScanType::READ_JSON_OBJECTS) {
		// read_json_objects always emits a single JSON column - it has no schema options
		JSONScan::AddReadJSONParameters(table_function);
		JSONScan::AddAutoDetectParameters(table_function);
	}
	table_function.table_scan_progress = ReadSingleJSONFileProgress;
	table_function.cardinality = ReadSingleJSONFileCardinality;
	table_function.get_metrics = ReadSingleJSONFileGetMetrics;
	table_function.function_info = std::move(function_info);
	return table_function;
}

TableFunction JSONFunctions::GetJSONTableFunction(Identifier name, shared_ptr<JSONScanInfo> function_info) {
	// every JSON read function is the single-file JSON reader wrapped into a multi-file function
	auto single_file_function = GetReadSingleJSONFileTableFunction(std::move(function_info));
	TableFunctionMultiFileSettings settings;
	settings.glob_input = FileGlobInput(FileGlobOptions::FALLBACK_GLOB, "json");
	settings.reader_type = "JSON";
	// the schema is determined by combining the schemas of up to 32 files - the keys of the files are unified, so a
	// file does not need to have every column of the combined schema
	settings.maximum_sample_files = 32;
	settings.combine_schema = ReadSingleJSONFileCombineSchema;
	settings.claim_batch = ReadSingleJSONFileClaimBatch;
	settings.finish_batch = ReadSingleJSONFileFinishBatch;
	settings.reports_bytes_scanned = true;
	auto result = TableFunctionMultiFileWrapper::CreateFunction(std::move(single_file_function), std::move(name),
	                                                            std::move(settings));
	return result;
}

static TableFunctionSet CreateJSONFunctionSet(Identifier name, shared_ptr<JSONScanInfo> function_info) {
	return MultiFileReader::CreateFunctionSet(
	    JSONFunctions::GetJSONTableFunction(std::move(name), std::move(function_info)));
}

static shared_ptr<JSONScanInfo> ReadJSONInfo(JSONFormat format) {
	return make_shared_ptr<JSONScanInfo>(JSONScanType::READ_JSON, format, JSONRecordType::AUTO_DETECT, true);
}

static shared_ptr<JSONScanInfo> ReadJSONObjectsInfo(JSONFormat format) {
	return make_shared_ptr<JSONScanInfo>(JSONScanType::READ_JSON_OBJECTS, format, JSONRecordType::RECORDS, false);
}

TableFunctionSet JSONFunctions::GetReadSingleJSONFileFunction() {
	TableFunctionSet function_set("read_single_json_file");
	function_set.AddFunction(GetReadSingleJSONFileTableFunction(ReadJSONInfo(JSONFormat::AUTO_DETECT)));
	return function_set;
}

TableFunctionSet JSONFunctions::GetReadJSONFunction() {
	return CreateJSONFunctionSet("read_json", ReadJSONInfo(JSONFormat::AUTO_DETECT));
}

TableFunctionSet JSONFunctions::GetReadNDJSONFunction() {
	return CreateJSONFunctionSet("read_ndjson", ReadJSONInfo(JSONFormat::NEWLINE_DELIMITED));
}

TableFunctionSet JSONFunctions::GetReadJSONAutoFunction() {
	return CreateJSONFunctionSet("read_json_auto", ReadJSONInfo(JSONFormat::AUTO_DETECT));
}

TableFunctionSet JSONFunctions::GetReadNDJSONAutoFunction() {
	return CreateJSONFunctionSet("read_ndjson_auto", ReadJSONInfo(JSONFormat::NEWLINE_DELIMITED));
}

TableFunctionSet JSONFunctions::GetReadJSONObjectsFunction() {
	return CreateJSONFunctionSet("read_json_objects", ReadJSONObjectsInfo(JSONFormat::AUTO_DETECT));
}

TableFunctionSet JSONFunctions::GetReadNDJSONObjectsFunction() {
	return CreateJSONFunctionSet("read_ndjson_objects", ReadJSONObjectsInfo(JSONFormat::NEWLINE_DELIMITED));
}

TableFunctionSet JSONFunctions::GetReadJSONObjectsAutoFunction() {
	return CreateJSONFunctionSet("read_json_objects_auto", ReadJSONObjectsInfo(JSONFormat::AUTO_DETECT));
}

} // namespace duckdb
