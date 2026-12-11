#include "rules_listing.hpp"

#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

namespace {

struct ListingInfo : public TableFunctionInfo {
	explicit ListingInfo(RulesListing listing_p) : listing(std::move(listing_p)) {
	}
	RulesListing listing;
};

struct ListingData : public TableFunctionData {
	vector<vector<Value>> rows;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<ListingData>();
		copy->rows = rows;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other) const override {
		return rows == other.Cast<ListingData>().rows;
	}
};

struct ListingState : public GlobalTableFunctionState {
	idx_t offset = 0;
};

unique_ptr<FunctionData> ListingBind(ClientContext &context, TableFunctionBindInput &input,
                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &listing = input.info->Cast<ListingInfo>().listing;
	for (auto &column : listing.columns) {
		names.emplace_back(column.first);
		return_types.push_back(column.second);
	}
	auto data = make_uniq<ListingData>();
	data->rows = listing.rows(context);
	std::sort(data->rows.begin(), data->rows.end(), [](const vector<Value> &a, const vector<Value> &b) {
		return StringValue::Get(a[0]) < StringValue::Get(b[0]);
	});
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> ListingInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<ListingState>();
}

void ListingFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &rows = input.bind_data->Cast<ListingData>().rows;
	auto &state = input.global_state->Cast<ListingState>();
	idx_t count = 0;
	while (state.offset < rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = rows[state.offset++];
		for (idx_t column = 0; column < row.size(); column++) {
			output.data[column].Append(row[column]);
		}
		count++;
	}
}

} // namespace

void RulesListing::Register(ExtensionLoader &loader) const {
	TableFunction function(Identifier(function_name), {}, ListingFunction, ListingBind, ListingInit);
	function.function_info = make_shared_ptr<ListingInfo>(*this);
	loader.RegisterFunction(function);
}

} // namespace duckdb
