#include "policy_statements.hpp"

#include "duckdb/catalog/default/default_types.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "policy_config.hpp"
#include "policy_errors.hpp"
#include "rules_listing.hpp"
#include "session_state.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// Parsed statements
//===--------------------------------------------------------------------===//
struct ParsedOverload {
	//! Empty for the overload of every other type
	string type_name;
	string parameter;
	string sql;
};

struct PolicyStatementData : public ParserExtensionParseData {
	PolicyKind kind = PolicyKind::MASK;
	bool drop = false;
	bool if_exists = false;
	string name;
	//! Masks
	vector<TagSelector> tags;
	vector<string> columns;
	vector<ParsedOverload> overloads;
	//! The IN of masks, the ON of row filters
	vector<TableSet> tables;
	//! Row filters
	string filter_sql;
	//! Visibility policies: the catalogs, schemas and entries they list (their tags are in `tags`)
	vector<vector<string>> objects;

	//! The statement, for messages: CREATE MASKING POLICY
	string What() const {
		return StringUtil::Format("%s %s POLICY", drop ? "DROP" : "CREATE", PolicyKindName(kind));
	}

	unique_ptr<ParserExtensionParseData> Copy() const override {
		return make_uniq<PolicyStatementData>(*this);
	}

	string ToString() const override {
		return What() + " " + SQLIdentifier::ToString(name);
	}
};

ParserExtensionPlanResult PlanPolicyStatement(ParserExtensionInfo *info, ClientContext &context,
                                              unique_ptr<ParserExtensionParseData> parse_data);

//===--------------------------------------------------------------------===//
// Grammar
//===--------------------------------------------------------------------===//
//! The statements, each a rule of its own that is transformed into a policy statement. Every rule of the extension is
//! prefixed with AccessPolicy, so that the transforms can find the parts of a statement by rule name
constexpr const char *CREATE_MASK_RULE =
    "AccessPolicyCreateMask <- 'CREATE' AccessPolicyTemporary? 'MASKING' 'POLICY' AccessPolicyName 'ON' "
    "AccessPolicyMaskTarget AccessPolicyIn? 'AS' List(AccessPolicyOverload)";
constexpr const char *CREATE_ROW_FILTER_RULE =
    "AccessPolicyCreateRowFilter <- 'CREATE' AccessPolicyTemporary? 'ROW' 'FILTER' 'POLICY' AccessPolicyName 'ON' "
    "List(AccessPolicyTables) 'USING' '(' AccessPolicyCondition ')'";
constexpr const char *CREATE_VISIBILITY_RULE =
    "AccessPolicyCreateVisibility <- 'CREATE' AccessPolicyTemporary? 'VISIBILITY' 'POLICY' AccessPolicyName 'ON' "
    "List(AccessPolicyVisibleObject)";
constexpr const char *DROP_RULE = "AccessPolicyDrop <- 'DROP' AccessPolicyTemporary? AccessPolicyKind 'POLICY' "
                                  "AccessPolicyIfExists? AccessPolicyName";

//! The rules that the statements are made of
const char *const PART_RULES[] = {
    "AccessPolicyTemporary <- 'TEMP' / 'TEMPORARY'",
    "AccessPolicyKind <- AccessPolicyMasking / AccessPolicyRowFilter / AccessPolicyVisibility",
    "AccessPolicyMasking <- 'MASKING'",
    "AccessPolicyRowFilter <- 'ROW' 'FILTER'",
    "AccessPolicyVisibility <- 'VISIBILITY'",
    "AccessPolicyIfExists <- 'IF' 'EXISTS'",
    "AccessPolicyName <- ColId",
    "AccessPolicyMaskTarget <- AccessPolicyTags / AccessPolicyColumns",
    "AccessPolicyTags <- 'TAG' List(AccessPolicyTag)",
    "AccessPolicyTag <- AccessPolicyName AccessPolicyTagValue?",
    "AccessPolicyTagValue <- '=' StringLiteral",
    "AccessPolicyColumns <- 'COLUMN' List(AccessPolicyQualifiedName)",
    "AccessPolicyIn <- 'IN' List(AccessPolicyTables)",
    "AccessPolicyTables <- AccessPolicyAllTables / AccessPolicyQualifiedName",
    "AccessPolicyAllTables <- 'ALL' 'TABLES' 'IN' AccessPolicyContainer AccessPolicyQualifiedName",
    "AccessPolicyContainer <- AccessPolicySchema / AccessPolicyCatalog",
    "AccessPolicySchema <- 'SCHEMA'",
    "AccessPolicyCatalog <- 'CATALOG'",
    // the kind of an object applies to the names after it, until the next kind
    "AccessPolicyVisibleObject <- AccessPolicyObjectKind? AccessPolicyQualifiedName AccessPolicyTagValue?",
    "AccessPolicyObjectKind <- AccessPolicyCatalog / AccessPolicySchema / AccessPolicyTable / AccessPolicyTagKind",
    "AccessPolicyTable <- 'TABLE'",
    "AccessPolicyTagKind <- 'TAG'",
    "AccessPolicyQualifiedName <- AccessPolicyName AccessPolicyNamePart*",
    "AccessPolicyNamePart <- '.' ColLabel",
    "AccessPolicyOverload <- '(' AccessPolicyName AccessPolicyType? ')' '->' AccessPolicyExpression",
    "AccessPolicyType <- Type",
    "AccessPolicyExpression <- Expression",
    "AccessPolicyCondition <- Expression",
};

//===--------------------------------------------------------------------===//
// Reading the parse result
//===--------------------------------------------------------------------===//
//! Calls `visit` on the children of a parse result
void ForEachChild(ParseResult &result, const std::function<void(ParseResult &child)> &visit) {
	switch (result.type) {
	case ParseResultType::LIST:
		for (auto &child : result.Cast<ListParseResult>().GetChildren()) {
			visit(child.get());
		}
		break;
	case ParseResultType::REPEAT:
		for (auto &child : result.Cast<RepeatParseResult>().GetChildren()) {
			visit(child.get());
		}
		break;
	case ParseResultType::OPTIONAL: {
		auto &optional = result.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			visit(optional.GetResult());
		}
		break;
	}
	case ParseResultType::CHOICE:
		visit(result.Cast<ChoiceParseResult>().GetResult());
		break;
	default:
		break;
	}
}

//! The results of the rule `name` under `result`, in order, not looking inside them
vector<reference<ParseResult>> FindAll(ParseResult &result, const string &name) {
	vector<reference<ParseResult>> found;
	std::function<void(ParseResult &)> visit = [&](ParseResult &child) {
		if (child.Name() == name) {
			found.push_back(child);
			return;
		}
		ForEachChild(child, visit);
	};
	ForEachChild(result, visit);
	return found;
}

optional_ptr<ParseResult> FindFirst(ParseResult &result, const string &name) {
	auto found = FindAll(result, name);
	return found.empty() ? nullptr : &found[0].get();
}

//! The first result of a rule that the grammar always matches under `result`
ParseResult &Require(ParseResult &result, const string &name) {
	auto found = FindFirst(result, name);
	if (!found) {
		throw InternalException("access_policies: no %s in the parse result of %s", name, result.Name());
	}
	return *found;
}

//! The value of the string literal under `result`
string ReadString(ParseResult &result) {
	optional_ptr<StringLiteralParseResult> literal;
	std::function<void(ParseResult &)> visit = [&](ParseResult &child) {
		if (!literal && child.type == ParseResultType::STRING) {
			literal = child.Cast<StringLiteralParseResult>();
		}
		ForEachChild(child, visit);
	};
	visit(result);
	if (!literal) {
		throw InternalException("access_policies: no string literal in %s", result.Name());
	}
	auto expression = literal->ToExpression();
	if (expression->GetExpressionClass() != ExpressionClass::CONSTANT) {
		throw ParserException("a tag value must be a string literal");
	}
	return expression->Cast<ConstantExpression>().GetLiteral().ToValue().ToString();
}

//! The text of the query that a parse result was matched from
string SourceText(PEGTransformer &transformer, ParseResult &result) {
	auto source = transformer.token_iterator.Source();
	if (!source) {
		throw InternalException("access_policies: the policy statements need the query text");
	}
	idx_t begin = NumericLimits<idx_t>::Maximum();
	idx_t end = 0;
	std::function<void(ParseResult &)> visit = [&](ParseResult &child) {
		auto offset = child.GetOffset();
		auto length = child.GetLength();
		if (offset.IsValid() && length.IsValid()) {
			begin = MinValue(begin, offset.GetIndex());
			end = MaxValue(end, offset.GetIndex() + length.GetIndex());
		}
		ForEachChild(child, visit);
	};
	visit(result);
	if (begin >= end) {
		throw InternalException("access_policies: cannot find the text of %s", result.Name());
	}
	return source->substr(begin, end - begin);
}

//! A name as written, without its quotes
string ReadName(PEGTransformer &transformer, ParseResult &result) {
	auto text = SourceText(transformer, result);
	if (text.size() < 2 || text[0] != '"') {
		return text;
	}
	return StringUtil::Replace(text.substr(1, text.size() - 2), "\"\"", "\"");
}

//! catalog.schema.table, one name per part
vector<string> ReadQualifiedName(PEGTransformer &transformer, ParseResult &result) {
	vector<string> parts {ReadName(transformer, Require(result, "AccessPolicyName"))};
	for (auto &part : FindAll(result, "AccessPolicyNamePart")) {
		auto &label = part.get().Cast<ListParseResult>().GetChild(1);
		parts.push_back(ReadName(transformer, label));
	}
	return parts;
}

[[noreturn]] void SyntaxError(const PolicyStatementData &data, const string &message) {
	throw ParserException("%s: %s", data.What(), message);
}

TableSet ReadTableSet(PEGTransformer &transformer, ParseResult &result, const PolicyStatementData &data) {
	TableSet table_set;
	auto all = FindFirst(result, "AccessPolicyAllTables");
	if (!all) {
		table_set.parts = ReadQualifiedName(transformer, result);
		if (table_set.parts.size() != 3) {
			SyntaxError(data, "a table must be named with its catalog and schema: catalog.schema.table");
		}
		return table_set;
	}
	table_set.parts = ReadQualifiedName(transformer, Require(*all, "AccessPolicyQualifiedName"));
	if (FindFirst(*all, "AccessPolicySchema")) {
		if (table_set.parts.size() != 2) {
			SyntaxError(data, "a schema must be named with its catalog: catalog.schema");
		}
	} else if (table_set.parts.size() != 1) {
		SyntaxError(data, "a catalog name has a single part");
	}
	return table_set;
}

vector<TableSet> ReadTableSets(PEGTransformer &transformer, ParseResult &result, const PolicyStatementData &data) {
	vector<TableSet> tables;
	for (auto &table_set : FindAll(result, "AccessPolicyTables")) {
		tables.push_back(ReadTableSet(transformer, table_set, data));
	}
	return tables;
}

void ReadMask(PEGTransformer &transformer, ParseResult &result, PolicyStatementData &data) {
	auto &target = Require(result, "AccessPolicyMaskTarget");
	for (auto &tag_result : FindAll(target, "AccessPolicyTag")) {
		TagSelector tag;
		tag.name = ReadName(transformer, Require(tag_result, "AccessPolicyName"));
		auto value = FindFirst(tag_result, "AccessPolicyTagValue");
		if (value) {
			tag.value = ReadString(*value);
		}
		data.tags.push_back(std::move(tag));
	}
	for (auto &column : FindAll(target, "AccessPolicyQualifiedName")) {
		auto parts = ReadQualifiedName(transformer, column);
		if (parts.size() != 1) {
			SyntaxError(data, "a column is named without its table, which IN names");
		}
		data.columns.push_back(std::move(parts[0]));
	}
	auto in = FindFirst(result, "AccessPolicyIn");
	if (in) {
		data.tables = ReadTableSets(transformer, *in, data);
	}
	for (auto &overload_result : FindAll(result, "AccessPolicyOverload")) {
		ParsedOverload overload;
		overload.parameter = ReadName(transformer, Require(overload_result, "AccessPolicyName"));
		auto type = FindFirst(overload_result, "AccessPolicyType");
		if (type) {
			auto text = SourceText(transformer, *type);
			if (StringUtil::Contains(text, "(") || StringUtil::Contains(text, "[")) {
				SyntaxError(data, "an overload names a type id, such as DECIMAL or LIST, without parameters");
			}
			// TIMESTAMP WITH TIME ZONE may be written with any spacing
			for (auto c : text) {
				if (!StringUtil::CharacterIsSpace(c)) {
					overload.type_name += StringUtil::CharacterToUpper(c);
				} else if (!overload.type_name.empty() && overload.type_name.back() != ' ') {
					overload.type_name += ' ';
				}
			}
		}
		overload.sql = SourceText(transformer, Require(overload_result, "AccessPolicyExpression"));
		data.overloads.push_back(std::move(overload));
	}
}

void ReadVisibility(PEGTransformer &transformer, ParseResult &result, PolicyStatementData &data) {
	enum class ObjectKind : uint8_t { NONE, CATALOG, SCHEMA, TABLE, TAG };
	auto kind = ObjectKind::NONE;
	for (auto &object : FindAll(result, "AccessPolicyVisibleObject")) {
		auto kind_result = FindFirst(object, "AccessPolicyObjectKind");
		if (kind_result) {
			if (FindFirst(*kind_result, "AccessPolicyCatalog")) {
				kind = ObjectKind::CATALOG;
			} else if (FindFirst(*kind_result, "AccessPolicySchema")) {
				kind = ObjectKind::SCHEMA;
			} else if (FindFirst(*kind_result, "AccessPolicyTable")) {
				kind = ObjectKind::TABLE;
			} else {
				kind = ObjectKind::TAG;
			}
		}
		auto parts = ReadQualifiedName(transformer, Require(object, "AccessPolicyQualifiedName"));
		auto value = FindFirst(object, "AccessPolicyTagValue");
		if (value && kind != ObjectKind::TAG) {
			SyntaxError(data, "only a TAG has a value");
		}
		switch (kind) {
		case ObjectKind::NONE:
			SyntaxError(data, "say what the first name is: CATALOG, SCHEMA, TABLE or TAG");
		case ObjectKind::CATALOG:
			if (parts.size() != 1) {
				SyntaxError(data, "a catalog name has a single part");
			}
			break;
		case ObjectKind::SCHEMA:
			if (parts.size() != 2) {
				SyntaxError(data, "a schema must be named with its catalog: catalog.schema");
			}
			break;
		case ObjectKind::TABLE:
			if (parts.size() != 3) {
				SyntaxError(data, "a table must be named with its catalog and schema: catalog.schema.table");
			}
			break;
		case ObjectKind::TAG: {
			if (parts.size() != 1) {
				SyntaxError(data, "a tag name has a single part");
			}
			TagSelector tag;
			tag.name = std::move(parts[0]);
			if (value) {
				tag.value = ReadString(*value);
			}
			data.tags.push_back(std::move(tag));
			continue;
		}
		}
		data.objects.push_back(std::move(parts));
	}
}

//! Reads what a CREATE statement of the kind says after the policy name
void ReadCreate(PEGTransformer &transformer, ParseResult &result, PolicyStatementData &data) {
	switch (data.kind) {
	case PolicyKind::MASK:
		ReadMask(transformer, result, data);
		return;
	case PolicyKind::ROW_FILTER:
		data.tables = ReadTableSets(transformer, result, data);
		data.filter_sql = SourceText(transformer, Require(result, "AccessPolicyCondition"));
		return;
	case PolicyKind::VISIBILITY:
		ReadVisibility(transformer, result, data);
		return;
	}
	throw InternalException("access_policies: unknown policy kind %d", static_cast<int>(data.kind));
}

//! The statement for a parse result of one of the statement rules
unique_ptr<SQLStatement> ReadStatement(PEGTransformer &transformer, ParseResult &result, PolicyKind kind, bool drop) {
	auto data = make_uniq<PolicyStatementData>();
	data->drop = drop;
	data->kind = kind;
	if (drop) {
		if (FindFirst(result, "AccessPolicyMasking")) {
			data->kind = PolicyKind::MASK;
		} else if (FindFirst(result, "AccessPolicyRowFilter")) {
			data->kind = PolicyKind::ROW_FILTER;
		} else if (FindFirst(result, "AccessPolicyVisibility")) {
			data->kind = PolicyKind::VISIBILITY;
		} else {
			throw InternalException("access_policies: no policy kind in the parse result of %s", result.Name());
		}
		data->if_exists = FindFirst(result, "AccessPolicyIfExists") != nullptr;
	} else if (!FindFirst(result, "AccessPolicyTemporary")) {
		SyntaxError(*data, "policies only live for the connection: write CREATE TEMP");
	}
	// the policy name comes before any other name in every statement
	data->name = ReadName(transformer, Require(result, "AccessPolicyName"));
	if (!drop) {
		ReadCreate(transformer, result, *data);
	}
	ParserExtension extension;
	extension.plan_function = PlanPolicyStatement;
	return make_uniq<ExtensionStatement>(std::move(extension), std::move(data));
}

template <PolicyKind KIND, bool DROP>
arena_ptr<TransformResultValue> FinalizeStatement(PEGTransformer &transformer, ParseResult &result) {
	return transformer.MakeResult<unique_ptr<SQLStatement>>(ReadStatement(transformer, result, KIND, DROP));
}

template <PolicyKind KIND, bool DROP>
arena_ptr<TransformProcess> TransformStatement(PEGTransformer &transformer, ParseResult &result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, result, FinalizeStatement<KIND, DROP>);
}

class PolicyGrammar final : public GrammarExtension {
public:
	PolicyGrammar()
	    : GrammarExtension(GRAMMAR_EXTENSION_NAME,
	                       "CREATE TEMP MASKING POLICY, CREATE TEMP ROW FILTER POLICY, CREATE TEMP VISIBILITY POLICY "
	                       "and DROP ... POLICY: the access policies of the connection") {
	}

	vector<GrammarChange> GetChanges() const override {
		vector<GrammarChange> changes;
		changes.push_back(GrammarChange::AddRule(CREATE_MASK_RULE, TransformStatement<PolicyKind::MASK, false>));
		changes.push_back(
		    GrammarChange::AddRule(CREATE_ROW_FILTER_RULE, TransformStatement<PolicyKind::ROW_FILTER, false>));
		changes.push_back(
		    GrammarChange::AddRule(CREATE_VISIBILITY_RULE, TransformStatement<PolicyKind::VISIBILITY, false>));
		changes.push_back(GrammarChange::AddRule(DROP_RULE, TransformStatement<PolicyKind::MASK, true>));
		for (auto rule : PART_RULES) {
			changes.push_back(GrammarChange::AddRule(rule));
		}
		for (auto statement : {"AccessPolicyCreateMask", "AccessPolicyCreateRowFilter", "AccessPolicyCreateVisibility",
		                       "AccessPolicyDrop"}) {
			changes.push_back(GrammarChange::PrependChoice("Statement", statement));
		}
		return changes;
	}
};

//===--------------------------------------------------------------------===//
// Building the policies
//===--------------------------------------------------------------------===//
//! Whether a column can have the type: the binder's pseudo types are not maskable
bool IsMaskableTypeId(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::INVALID:
	case LogicalTypeId::SQLNULL:
	case LogicalTypeId::UNKNOWN:
	case LogicalTypeId::ANY:
	case LogicalTypeId::UNBOUND:
	case LogicalTypeId::STRING_LITERAL:
	case LogicalTypeId::INTEGER_LITERAL:
		return false;
	default:
		return true;
	}
}

MaskOverload BuildOverload(ClientContext &context, const ParsedOverload &parsed, const string &policy) {
	MaskOverload overload;
	overload.parameter = parsed.parameter;
	overload.expression = PolicySQL::PrepareMask(context, parsed.sql, policy);
	if (parsed.type_name.empty()) {
		return overload;
	}
	if (parsed.type_name == "JSON") {
		overload.json = true;
		overload.type_name = parsed.type_name;
		return overload;
	}
	overload.type_id = DefaultTypeGenerator::GetDefaultType(Identifier(parsed.type_name));
	if (!IsMaskableTypeId(overload.type_id)) {
		PolicyError::InvalidPolicy(
		    StringUtil::Format("masking policy \"%s\": unknown type \"%s\"", policy, parsed.type_name));
	}
	overload.type_name = LogicalTypeIdToString(overload.type_id);
	return overload;
}

MaskPolicy BuildMask(ClientContext &context, const PolicyStatementData &data) {
	MaskPolicy mask;
	mask.name = data.name;
	mask.tags = data.tags;
	mask.columns = data.columns;
	mask.tables = data.tables;
	for (auto &parsed : data.overloads) {
		auto overload = BuildOverload(context, parsed, mask.name);
		for (auto &existing : mask.overloads) {
			if (existing.type_name == overload.type_name) {
				PolicyError::InvalidPolicy(
				    StringUtil::Format("masking policy \"%s\" has more than one overload for %s", mask.name,
				                       overload.type_name.empty() ? "every other type" : "type " + overload.type_name));
			}
		}
		mask.overloads.push_back(std::move(overload));
	}
	return mask;
}

RowFilterPolicy BuildRowFilter(ClientContext &context, const PolicyStatementData &data) {
	RowFilterPolicy filter;
	filter.name = data.name;
	filter.tables = data.tables;
	filter.filter = PolicySQL::PrepareFilter(context, data.filter_sql, filter.name);
	return filter;
}

VisibilityPolicy BuildVisibility(const PolicyStatementData &data) {
	VisibilityPolicy policy;
	policy.name = data.name;
	policy.objects = data.objects;
	policy.tags = data.tags;
	return policy;
}

//===--------------------------------------------------------------------===//
// Planning and running
//===--------------------------------------------------------------------===//
//! The change a policy statement makes, checked when it is planned, made when it runs
struct PolicyChange : public TableFunctionInfo {
	PolicyKind kind = PolicyKind::MASK;
	bool drop = false;
	bool if_exists = false;
	string name;
	optional<MaskPolicy> mask;
	optional<RowFilterPolicy> row_filter;
	optional<VisibilityPolicy> visibility;
};

struct PolicyChangeData : public TableFunctionData {
	explicit PolicyChangeData(shared_ptr<PolicyChange> change_p) : change(std::move(change_p)) {
	}
	shared_ptr<PolicyChange> change;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PolicyChangeData>(change);
	}
	bool Equals(const FunctionData &other) const override {
		return change == other.Cast<PolicyChangeData>().change;
	}
};

struct PolicyChangeState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> PolicyChangeBind(ClientContext &context, TableFunctionBindInput &input,
                                          vector<LogicalType> &return_types, vector<Identifier> &names) {
	names.emplace_back("Success");
	return_types.push_back(LogicalType::BOOLEAN);
	return make_uniq<PolicyChangeData>(make_shared_ptr<PolicyChange>(input.info->Cast<PolicyChange>()));
}

unique_ptr<GlobalTableFunctionState> PolicyChangeInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<PolicyChangeState>();
}

void PolicyChangeFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<PolicyChangeState>();
	if (state.done) {
		return;
	}
	state.done = true;
	auto &change = *input.bind_data->Cast<PolicyChangeData>().change;
	auto &policies = AccessPoliciesState::GetOrCreate(context);
	if (change.drop) {
		policies.Drop(context, change.kind, change.name, change.if_exists);
	} else if (change.mask) {
		policies.CreateMask(*change.mask);
	} else if (change.row_filter) {
		policies.CreateRowFilter(*change.row_filter);
	} else if (change.visibility) {
		policies.CreateVisibility(context, *change.visibility);
	}
}

//! The policy that a CREATE statement creates
void BuildPolicy(ClientContext &context, const PolicyStatementData &data, PolicyChange &change) {
	switch (data.kind) {
	case PolicyKind::MASK:
		change.mask = BuildMask(context, data);
		return;
	case PolicyKind::ROW_FILTER:
		change.row_filter = BuildRowFilter(context, data);
		return;
	case PolicyKind::VISIBILITY:
		change.visibility = BuildVisibility(data);
		return;
	}
	throw InternalException("access_policies: unknown policy kind %d", static_cast<int>(data.kind));
}

ParserExtensionPlanResult PlanPolicyStatement(ParserExtensionInfo *info, ClientContext &context,
                                              unique_ptr<ParserExtensionParseData> parse_data) {
	auto &data = parse_data->Cast<PolicyStatementData>();
	AccessPoliciesState::CheckUnlocked(context, data.What());
	auto change = make_shared_ptr<PolicyChange>();
	change->kind = data.kind;
	change->drop = data.drop;
	change->if_exists = data.if_exists;
	change->name = data.name;
	if (!data.drop) {
		BuildPolicy(context, data, *change);
	}
	ParserExtensionPlanResult result;
	result.function = TableFunction(Identifier(POLICY_STATEMENT_FUNCTION), {}, PolicyChangeFunction, PolicyChangeBind,
	                                PolicyChangeInit);
	result.function.function_info = std::move(change);
	result.return_type = StatementReturnType::NOTHING;
	return result;
}

//===--------------------------------------------------------------------===//
// Listing
//===--------------------------------------------------------------------===//
vector<vector<Value>> ListPolicies(ClientContext &context) {
	vector<vector<Value>> rows;
	auto policies = AccessPoliciesState::CurrentPolicies(context);
	if (!policies) {
		return rows;
	}
	for (auto &mask : policies->masks) {
		rows.push_back({Value(mask.name), Value("MASKING"), Value(mask.TargetString()), Value(mask.BodyString())});
	}
	for (auto &filter : policies->row_filters) {
		rows.push_back(
		    {Value(filter.name), Value("ROW FILTER"), Value(filter.TargetString()), Value(filter.BodyString())});
	}
	// a connection with visibility policies can't list its policies, which name what it may not see
	return rows;
}

} // namespace

void PolicyStatements::Register(ExtensionLoader &loader) {
	GrammarExtension::Register(loader.GetDatabaseInstance(), make_shared_ptr<PolicyGrammar>());

	RulesListing listing;
	listing.function_name = "duckdb_access_policies";
	listing.columns = {{"policy_name", LogicalType::VARCHAR},
	                   {"policy_type", LogicalType::VARCHAR},
	                   {"target", LogicalType::VARCHAR},
	                   {"body", LogicalType::VARCHAR}};
	listing.rows = ListPolicies;
	listing.Register(loader);
}

bool PolicyStatements::IsPolicyStatement(SQLStatement &statement) {
	return statement.type == StatementType::EXTENSION_STATEMENT &&
	       statement.Cast<ExtensionStatement>().extension.plan_function == PlanPolicyStatement;
}

} // namespace duckdb
