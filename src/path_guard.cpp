#include "path_guard.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "ducklake_metadata.hpp"

#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#endif

namespace duckdb {

//! Marks normalized remote paths, so that they never compare equal to a local path
static constexpr const char *REMOTE_PREFIX = "//remote/";

static vector<string> SplitComponents(const string &path) {
	vector<string> result;
	for (auto &part : StringUtil::Split(path, '/')) {
		if (!part.empty()) {
			result.push_back(part);
		}
	}
	return result;
}

//! Collapses "//", "." and "..", and lowercases. The input must be absolute
static string LexicalNormalize(const string &path) {
	vector<string> components;
	for (auto &part : SplitComponents(path)) {
		if (part == ".") {
			continue;
		}
		if (part == "..") {
			if (!components.empty()) {
				components.pop_back();
			}
			continue;
		}
		components.push_back(part);
	}
	string result = "/" + StringUtil::Join(components, "/");
	return StringUtil::Lower(result);
}

static bool TryRealPath(const string &path, string &result) {
#ifdef _WIN32
	char buffer[MAX_PATH];
	if (!_fullpath(buffer, path.c_str(), MAX_PATH)) {
		return false;
	}
	result = buffer;
	return true;
#else
	auto resolved = realpath(path.c_str(), nullptr);
	if (!resolved) {
		return false;
	}
	result = resolved;
	free(resolved);
	return true;
#endif
}

//! Follows symbolic links in the longest prefix of the path that exists
static string ResolveExistingPrefix(const string &path) {
	auto components = SplitComponents(path);
	for (idx_t keep = components.size(); keep > 0; keep--) {
		vector<string> prefix(components.begin(), components.begin() + NumericCast<int64_t>(keep));
		string resolved;
		if (!TryRealPath("/" + StringUtil::Join(prefix, "/"), resolved)) {
			continue;
		}
		vector<string> rest(components.begin() + NumericCast<int64_t>(keep), components.end());
		if (rest.empty()) {
			return resolved;
		}
		return resolved + "/" + StringUtil::Join(rest, "/");
	}
	return path;
}

static bool IsRemote(const string &path, string &rest) {
	auto pos = path.find("://");
	if (pos == string::npos || pos == 0) {
		return false;
	}
	for (idx_t i = 0; i < pos; i++) {
		if (!StringUtil::CharacterIsAlphaNumeric(path[i]) && path[i] != '+' && path[i] != '-' && path[i] != '.') {
			return false;
		}
	}
	rest = path.substr(pos + 3);
	return true;
}

vector<string> PathGuard::Normalize(ClientContext &context, const string &path_p, const vector<string> &extra_bases) {
	auto path = StringUtil::Replace(path_p, "\\", "/");
	StringUtil::Trim(path);
	if (StringUtil::StartsWith(StringUtil::Lower(path), "file://")) {
		path = path.substr(7);
	} else if (StringUtil::StartsWith(StringUtil::Lower(path), "file:")) {
		path = path.substr(5);
	}
	string remote_rest;
	if (IsRemote(path, remote_rest)) {
		// remote paths: the scheme is dropped, so that aliases of the same store (s3://, s3a://, ...) compare equal
		return {REMOTE_PREFIX + StringUtil::Lower(StringUtil::Join(SplitComponents(remote_rest), "/"))};
	}
	auto &fs = FileSystem::GetFileSystem(context);
	if (StringUtil::StartsWith(path, "~")) {
		path = fs.ExpandPath(path);
	}
	vector<string> bases;
	if (!path.empty() && path[0] == '/') {
		bases.push_back(string());
	} else {
		bases.push_back(FileSystem::GetWorkingDirectory());
		Value search_path;
		if (context.TryGetCurrentSetting("file_search_path", search_path) && !search_path.IsNull()) {
			for (auto &entry : StringUtil::Split(search_path.ToString(), ',')) {
				auto base = entry;
				StringUtil::Trim(base);
				if (!base.empty()) {
					bases.push_back(base);
				}
			}
		}
		for (auto &base : extra_bases) {
			bases.push_back(base);
		}
	}
	vector<string> result;
	for (auto &base : bases) {
		auto full = base.empty() ? path : base + "/" + path;
		if (full.empty() || full[0] != '/') {
			full = FileSystem::GetWorkingDirectory() + "/" + full;
		}
		auto lexical = LexicalNormalize(full);
		result.push_back(lexical);
		auto resolved = LexicalNormalize(ResolveExistingPrefix(LexicalNormalize(full)));
		if (resolved != lexical) {
			result.push_back(resolved);
		}
		// resolve links in the path as written as well: "a/link/.." does not resolve to "a" on disk
		auto resolved_raw = ResolveExistingPrefix(full);
		if (resolved_raw != full) {
			auto normalized = LexicalNormalize(resolved_raw);
			if (normalized != lexical && normalized != resolved) {
				result.push_back(normalized);
			}
		}
	}
	return result;
}

static bool HasGlobCharacters(const string &component) {
	return component.find_first_of("*?[") != string::npos;
}

bool PathGuard::PatternReaches(const string &pattern, const string &path) {
	auto pattern_remote = StringUtil::StartsWith(pattern, REMOTE_PREFIX);
	auto path_remote = StringUtil::StartsWith(path, REMOTE_PREFIX);
	if (pattern_remote != path_remote) {
		return false;
	}
	auto pattern_components = SplitComponents(pattern);
	auto path_components = SplitComponents(path);
	for (idx_t i = 0; i < path_components.size(); i++) {
		if (i >= pattern_components.size()) {
			// the pattern only names paths above the closed path
			return false;
		}
		auto &component = pattern_components[i];
		if (component.find("**") != string::npos || component.find('{') != string::npos) {
			// recursive globs and brace alternatives can reach anything below this point
			return true;
		}
		if (HasGlobCharacters(component)) {
			auto &target = path_components[i];
			if (!Glob(target.c_str(), target.size(), component.c_str(), component.size())) {
				return false;
			}
			continue;
		}
		if (component != path_components[i]) {
			return false;
		}
	}
	return true;
}

vector<ClosedPath> PathGuard::GetClosedPaths(ClientContext &context) {
	vector<ClosedPath> result;
	auto &db_manager = DatabaseManager::Get(context);
	vector<string> database_directories;
	for (auto &path : db_manager.GetAttachedDatabasePaths()) {
		auto normalized_paths = Normalize(context, path);
		for (auto &normalized : normalized_paths) {
			for (auto suffix : {"", ".wal", ".wal.checkpoint", ".wal.recovery"}) {
				result.push_back({normalized + suffix, "the file of an attached database"});
			}
		}
		auto separator = path.find_last_of('/');
		if (separator != string::npos) {
			database_directories.push_back(path.substr(0, separator));
		}
	}
	for (auto &database : db_manager.GetDatabases(context)) {
		if (database->IsSystem() || !DuckLakeMetadata::IsDuckLake(database->GetCatalog())) {
			continue;
		}
		auto name = database->GetName().GetIdentifierName();
		for (auto &data_path : DuckLakeMetadata::GetDataPaths(context, *database)) {
			// a relative data path may be resolved against the directory of the metadata as well
			for (auto &normalized : Normalize(context, data_path, database_directories)) {
				result.push_back({normalized, StringUtil::Format("the data path of DuckLake catalog \"%s\"", name)});
			}
		}
	}
	return result;
}

void PathGuard::Check(ClientContext &context, const vector<ClosedPath> &closed, const string &path,
                      const string &what) {
	if (closed.empty()) {
		return;
	}
	for (auto &candidate : Normalize(context, path)) {
		for (auto &closed_path : closed) {
			if (PatternReaches(candidate, closed_path.path)) {
				throw PermissionException("access_policies: %s is refused: \"%s\" is in %s, which cannot be read or "
				                          "written directly while policies are set",
				                          what, path, closed_path.description);
			}
		}
	}
}

void PathGuard::CheckValue(ClientContext &context, const vector<ClosedPath> &closed, const Value &value,
                           const string &what) {
	if (value.IsNull()) {
		return;
	}
	auto &type = value.type();
	switch (type.InternalType()) {
	case PhysicalType::VARCHAR:
		if (type.id() == LogicalTypeId::VARCHAR) {
			Check(context, closed, StringValue::Get(value), what);
		}
		break;
	case PhysicalType::LIST:
		for (auto &child : ListValue::GetChildren(value)) {
			CheckValue(context, closed, child, what);
		}
		break;
	case PhysicalType::ARRAY:
		for (auto &child : ArrayValue::GetChildren(value)) {
			CheckValue(context, closed, child, what);
		}
		break;
	case PhysicalType::STRUCT:
		for (auto &child : StructValue::GetChildren(value)) {
			CheckValue(context, closed, child, what);
		}
		break;
	default:
		break;
	}
}

} // namespace duckdb
