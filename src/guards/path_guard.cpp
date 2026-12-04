#include "path_guard.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "ducklake_metadata.hpp"
#include "policy_errors.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Normalizing paths
//===--------------------------------------------------------------------===//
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

//! What follows "scheme://" in a URL, for any scheme: also for the schemes of extensions that are not loaded
static optional<string> RemoteLocation(const string &path) {
	auto pos = path.find("://");
	if (pos == string::npos || pos == 0) {
		return nullopt;
	}
	for (idx_t i = 0; i < pos; i++) {
		if (!StringUtil::CharacterIsAlphaNumeric(path[i]) && path[i] != '+' && path[i] != '-' && path[i] != '.') {
			return nullopt;
		}
	}
	return path.substr(pos + 3);
}

static string MakeAbsolute(const string &path) {
	return !path.empty() && path[0] == '/' ? path : FileSystem::GetWorkingDirectory() + "/" + path;
}

//! Follows symbolic links one component at a time, as the operating system does: "a/link/.." is the parent of the
//! target of the link, not "a"
static string ResolveComponentWise(FileSystem &fs, const string &absolute_path) {
	string current;
	for (auto &component : SplitComponents(absolute_path)) {
		current = fs.CanonicalizePath(current + "/" + component);
	}
	return current.empty() ? "/" : current;
}

//! The forms a path can take once resolved: relative paths are resolved against the working directory, every entry
//! of file_search_path and `extra_bases`; symbolic links are followed where the path exists; the result is lowercased.
//! Remote paths lose their scheme, so that aliases of the same store (s3://, s3a://, ...) compare equal
static vector<string> Normalize(ClientContext &context, const string &path_p,
                                const vector<string> &extra_bases = vector<string>()) {
	auto path = StringUtil::Replace(path_p, "\\", "/");
	StringUtil::Trim(path);
	if (StringUtil::StartsWith(StringUtil::Lower(path), "file://")) {
		path = path.substr(7);
	} else if (StringUtil::StartsWith(StringUtil::Lower(path), "file:")) {
		path = path.substr(5);
	}
	auto remote = RemoteLocation(path);
	if (remote) {
		return {REMOTE_PREFIX + StringUtil::Lower(StringUtil::Join(SplitComponents(*remote), "/"))};
	}
	auto &fs = FileSystem::GetFileSystem(context);
	if (StringUtil::StartsWith(path, "~")) {
		path = fs.ExpandPath(path);
	}
	vector<string> bases;
	if (!path.empty() && path[0] == '/') {
		bases.emplace_back();
	} else {
		bases.push_back(FileSystem::GetWorkingDirectory());
		Value search_path;
		if (context.TryGetCurrentSetting("file_search_path", search_path) && !search_path.IsNull()) {
			for (auto &entry : StringUtil::Split(search_path.ToString(), ',')) {
				StringUtil::Trim(entry);
				if (!entry.empty()) {
					bases.push_back(entry);
				}
			}
		}
		bases.insert(bases.end(), extra_bases.begin(), extra_bases.end());
	}
	vector<string> result;
	auto add = [&](const string &form) {
		auto normalized = StringUtil::Lower(form);
		if (std::find(result.begin(), result.end(), normalized) == result.end()) {
			result.push_back(std::move(normalized));
		}
	};
	for (auto &base : bases) {
		auto full = MakeAbsolute(base.empty() ? path : base + "/" + path);
		// as written, with "." and ".." collapsed
		add(fs.FileSystem::CanonicalizePath(full));
		// with the symbolic links in the part of the path that exists followed
		add(fs.CanonicalizePath(full));
		if (StringUtil::Contains(full, "..")) {
			add(ResolveComponentWise(fs, full));
		}
	}
	return result;
}

static bool HasGlobCharacters(const string &component) {
	return component.find_first_of("*?[") != string::npos;
}

//! Whether a normalized pattern can match the normalized path, a path under it, or a directory above it
static bool PatternReaches(const string &pattern, const string &path) {
	if (StringUtil::StartsWith(pattern, REMOTE_PREFIX) != StringUtil::StartsWith(path, REMOTE_PREFIX)) {
		return false;
	}
	auto pattern_components = SplitComponents(pattern);
	auto path_components = SplitComponents(path);
	for (idx_t i = 0; i < path_components.size(); i++) {
		if (i >= pattern_components.size()) {
			// the pattern names a directory above the closed path, and directories are read and written recursively
			return true;
		}
		auto &component = pattern_components[i];
		if (component.find("**") != string::npos || component.find('{') != string::npos) {
			// recursive globs and brace alternatives can reach anything below this point
			return true;
		}
		auto &target = path_components[i];
		if (HasGlobCharacters(component) ? !Glob(target.c_str(), target.size(), component.c_str(), component.size())
		                                 : component != target) {
			return false;
		}
	}
	return true;
}

//===--------------------------------------------------------------------===//
// Closed paths
//===--------------------------------------------------------------------===//
static vector<ClosedPath> GetClosedPaths(ClientContext &context) {
	vector<ClosedPath> result;
	auto &fs = FileSystem::GetFileSystem(context);
	auto &db_manager = DatabaseManager::Get(context);
	vector<string> database_directories;
	for (auto &path : db_manager.GetAttachedDatabasePaths()) {
		for (auto &normalized : Normalize(context, path)) {
			for (auto suffix : {"", ".wal", ".wal.checkpoint", ".wal.recovery"}) {
				result.push_back({normalized + suffix, "the file of an attached database"});
			}
		}
		auto canonical = fs.CanonicalizePath(MakeAbsolute(path));
		database_directories.push_back(canonical.substr(0, canonical.find_last_of('/')));
	}
	for (auto &database : db_manager.GetDatabases(context)) {
		if (database->IsSystem() || !DuckLakeMetadata::IsDuckLake(database->GetCatalog())) {
			continue;
		}
		auto description =
		    StringUtil::Format("the data of DuckLake catalog \"%s\"", database->GetName().GetIdentifierName());
		for (auto &data_path : DuckLakeMetadata::GetDataPaths(context, *database)) {
			// a relative data path may be resolved against the directory of the metadata as well
			for (auto &normalized : Normalize(context, data_path, database_directories)) {
				result.push_back({normalized, description});
			}
		}
	}
	return result;
}

PathGuard::PathGuard(ClientContext &context_p) : context(context_p) {
}

const vector<ClosedPath> &PathGuard::ClosedPaths() {
	if (!closed) {
		closed = GetClosedPaths(context);
	}
	return *closed;
}

void PathGuard::Check(const string &path, const string &what) {
	auto &closed_paths = ClosedPaths();
	if (closed_paths.empty()) {
		return;
	}
	for (auto &candidate : Normalize(context, path)) {
		for (auto &closed_path : closed_paths) {
			if (PatternReaches(candidate, closed_path.path)) {
				throw PermissionException(PolicyError::Format("%s is refused: \"%s\" is in %s, which cannot be read or "
				                                              "written directly while policies are set",
				                                              what, path, closed_path.description));
			}
		}
	}
}

void PathGuard::CheckValue(const Value &value, const string &what) {
	if (value.IsNull()) {
		return;
	}
	// fails closed: a type that is not known to carry no path, and whose paths cannot be read here, is refused (a
	// VARIANT keeps its string in a BLOB, which a file function would read as a path all the same)
	auto &type = value.type();
	switch (type.id()) {
	case LogicalTypeId::VARCHAR:
		Check(StringValue::Get(value), what);
		return;
	case LogicalTypeId::ENUM:
		Check(value.ToString(), what);
		return;
	case LogicalTypeId::LIST:
	case LogicalTypeId::MAP:
		for (auto &child : ListValue::GetChildren(value)) {
			CheckValue(child, what);
		}
		return;
	case LogicalTypeId::ARRAY:
		for (auto &child : ArrayValue::GetChildren(value)) {
			CheckValue(child, what);
		}
		return;
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::UNION:
		for (auto &child : StructValue::GetChildren(value)) {
			CheckValue(child, what);
		}
		return;
	case LogicalTypeId::SQLNULL:
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::INTERVAL:
	case LogicalTypeId::UUID:
		return;
	default:
		throw PermissionException(PolicyError::Format("%s is refused: an argument of type %s cannot be checked for "
		                                              "closed paths while policies are set (give paths as VARCHAR)",
		                                              what, type.ToString()));
	}
}

} // namespace duckdb
