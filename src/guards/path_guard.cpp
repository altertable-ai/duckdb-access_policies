#include "path_guard.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "ducklake_metadata.hpp"
#include "visibility.hpp"
#include "policy_errors.hpp"

#ifndef _WIN32
#include <sys/stat.h>
#endif
#ifdef __APPLE__
#include <fcntl.h>
#include <sys/param.h>
#include <unistd.h>
#endif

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

#ifdef __APPLE__
//! The path that the system gives for an absolute path, where it or a directory above it exists. Names that are not
//! symbolic links lead to another file too: the firmlink of a volume, an open descriptor under /dev/fd, a file id
//! under /.vol
static string SystemPath(FileSystem &fs, const string &absolute_path) {
	string current = absolute_path;
	string remainder;
	while (current.size() > 1) {
		struct stat info;
		if (stat(current.c_str(), &info) == 0) {
			if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) {
				break;
			}
			auto descriptor = open(current.c_str(), O_EVTONLY | O_CLOEXEC);
			if (descriptor < 0) {
				break;
			}
			char buffer[MAXPATHLEN];
			auto found = fcntl(descriptor, F_GETPATH, buffer) == 0;
			close(descriptor);
			if (!found) {
				break;
			}
			return fs.FileSystem::CanonicalizePath(string(buffer) + "/" + remainder);
		}
		auto slash = current.find_last_of('/');
		remainder = current.substr(slash + 1) + "/" + remainder;
		current = current.substr(0, slash);
	}
	return absolute_path;
}
#endif

//! The strings a path may be opened as. The first two are what DuckDB opens: the path as given, and as DuckDB expands
//! it ("~", and the file URLs it knows). The last reads it more loosely than DuckDB does: backslashes as separators,
//! no surrounding whitespace, a "file:" prefix in any case
static vector<string> PathReadings(FileSystem &fs, const string &path_p) {
	vector<string> result;
	auto add = [&](const string &reading) {
		if (std::find(result.begin(), result.end(), reading) == result.end()) {
			result.push_back(reading);
		}
	};
	add(path_p);
	add(fs.ExpandPath(path_p));
	auto path = StringUtil::Replace(path_p, "\\", "/");
	StringUtil::Trim(path);
	if (StringUtil::StartsWith(StringUtil::Lower(path), "file://")) {
		path = path.substr(7);
	} else if (StringUtil::StartsWith(StringUtil::Lower(path), "file:")) {
		path = path.substr(5);
	}
	if (StringUtil::StartsWith(path, "~")) {
		path = fs.ExpandPath(path);
	}
	add(path);
	return result;
}

//! The forms a path can take once resolved: relative paths are resolved against the working directory, every entry
//! of file_search_path and `extra_bases`; symbolic links are followed where the path exists; the result is lowercased.
//! Remote paths lose their scheme, so that aliases of the same store (s3://, s3a://, ...) compare equal
static vector<string> Normalize(ClientContext &context, const string &path_p,
                                const vector<string> &extra_bases = vector<string>()) {
	auto &fs = FileSystem::GetFileSystem(context);
	vector<string> result;
	auto add = [&](const string &form) {
		auto normalized = StringUtil::Lower(form);
		if (std::find(result.begin(), result.end(), normalized) == result.end()) {
			result.push_back(std::move(normalized));
		}
	};
	for (auto &path : PathReadings(fs, path_p)) {
		auto remote = RemoteLocation(path);
		if (remote) {
			add(REMOTE_PREFIX + StringUtil::Join(SplitComponents(*remote), "/"));
			if (FileSystem::IsRemoteFile(path)) {
				continue;
			}
			// a scheme that no file system is known for is opened as a local path, under a directory "scheme:"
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
		for (auto &base : bases) {
			auto full = MakeAbsolute(base.empty() ? path : base + "/" + path);
			// as written, with "." and ".." collapsed
			add(fs.FileSystem::CanonicalizePath(full));
			// with the symbolic links in the part of the path that exists followed
			add(fs.CanonicalizePath(full));
			if (StringUtil::Contains(full, "..")) {
				add(ResolveComponentWise(fs, full));
			}
#ifdef __APPLE__
			add(SystemPath(fs, full));
#endif
		}
	}
	return result;
}

static bool HasGlobCharacters(const string &component) {
	return component.find_first_of("*?[") != string::npos;
}

//! Whether a normalized pattern can match the normalized path, a path under it, or a directory above it. A `literal`
//! pattern is a path: its glob characters are part of its names
static bool PatternReaches(const string &pattern, const string &path, bool literal = false) {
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
		auto &target = path_components[i];
		if (literal) {
			if (component != target) {
				return false;
			}
			continue;
		}
		if (component.find("**") != string::npos || component.find('{') != string::npos) {
			// recursive globs and brace alternatives can reach anything below this point
			return true;
		}
		if (HasGlobCharacters(component) ? !Glob(target.c_str(), target.size(), component.c_str(), component.size())
		                                 : component != target) {
			return false;
		}
	}
	return true;
}

//! Whether the path is a symbolic link itself (where links can't be told apart, any path may be one)
static bool MayBeSymbolicLink(const string &path) {
#ifdef _WIN32
	return true;
#else
	struct stat info;
	return lstat(path.c_str(), &info) == 0 && S_ISLNK(info.st_mode);
#endif
}

//! Normalize() for the many absolute paths that a DuckLake catalog records: their directories are shared, so each is
//! resolved once, and a path is resolved on its own only when it is a symbolic link. Gives the same forms as
//! Normalize(), which resolving each path takes a system call per component for
class RecordedPathNormalizer {
public:
	explicit RecordedPathNormalizer(ClientContext &context_p) : context(context_p) {
	}

	vector<string> Normalize(const string &path_p) {
		auto path = path_p;
		while (path.size() > 1 && path.back() == '/') {
			path.pop_back();
		}
		auto slash = path.find_last_of('/');
		auto name = path.substr(slash + 1);
		bool plain = !path.empty() && path[0] == '/' && slash != 0 && path.find('\\') == string::npos &&
		             !StringUtil::Contains(path, "..") && name != "." && !MayBeSymbolicLink(path);
		if (!plain) {
			return duckdb::Normalize(context, path_p);
		}
		auto directory = path.substr(0, slash);
		auto entry = directories.find(directory);
		if (entry == directories.end()) {
			entry = directories.emplace(directory, duckdb::Normalize(context, directory)).first;
		}
		vector<string> result;
		for (auto &form : entry->second) {
			result.push_back(form + "/" + StringUtil::Lower(name));
		}
		return result;
	}

private:
	ClientContext &context;
	//! The forms of each directory resolved so far
	unordered_map<string, vector<string>> directories;
};

//===--------------------------------------------------------------------===//
// Closed paths
//===--------------------------------------------------------------------===//
static vector<ClosedPath> GetClosedPaths(ClientContext &context, Visibility &visibility) {
	vector<ClosedPath> result;
	auto &fs = FileSystem::GetFileSystem(context);
	auto &db_manager = DatabaseManager::Get(context);
	vector<string> database_directories;
	for (auto &path : db_manager.GetAttachedDatabasePaths()) {
		for (auto &normalized : Normalize(context, path)) {
			// DuckDB's write-ahead log files, then SQLite's, which can hold the metadata of a DuckLake catalog
			for (auto suffix : {"", ".wal", ".wal.checkpoint", ".wal.recovery", "-wal", "-shm", "-journal"}) {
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
		auto name = database->GetName().GetIdentifierName();
		// a catalog that is not visible is not named
		auto description = visibility.CatalogVisible(name)
		                       ? StringUtil::Format("the data of DuckLake catalog \"%s\"", name)
		                       : string("the data of an attached DuckLake catalog");
		for (auto &data_path : DuckLakeMetadata::GetDataPaths(context, *database)) {
			// a relative data path may be resolved against the directory of the metadata as well
			for (auto &normalized : Normalize(context, data_path, database_directories)) {
				result.push_back({normalized, description});
			}
		}
		RecordedPathNormalizer recorded(context);
		for (auto &path : DuckLakeMetadata::GetRecordedPaths(context, *database)) {
			for (auto &normalized : recorded.Normalize(path)) {
				result.push_back({normalized, description});
			}
		}
	}
	return result;
}

PathGuard::PathGuard(ClientContext &context_p, Visibility &visibility_p)
    : context(context_p), visibility(visibility_p) {
}

const vector<ClosedPath> &PathGuard::ClosedPaths() {
	if (!closed) {
		closed = GetClosedPaths(context, visibility);
	}
	return *closed;
}

void PathGuard::Check(const string &path, const string &what) {
	auto &closed_paths = ClosedPaths();
	if (closed_paths.empty()) {
		return;
	}
	auto refuse = [&](const ClosedPath &closed_path) {
		throw PermissionException(PolicyError::Format("%s is refused: \"%s\" is in %s, which cannot be read or "
		                                              "written directly while policies are set",
		                                              what, path, closed_path.description));
	};
	for (auto &candidate : Normalize(context, path)) {
		for (auto &closed_path : closed_paths) {
			if (PatternReaches(candidate, closed_path.path)) {
				refuse(closed_path);
			}
		}
	}
	if (!FileSystem::HasGlob(path) || FileSystem::IsRemoteFile(path)) {
		return;
	}
	// the text of a glob does not tell which symbolic links its components match: the files it matches do
	auto &fs = FileSystem::GetFileSystem(context);
	//! Per directory of a match, whether a file in it can be a closed path
	unordered_map<string, bool> directories;
	for (auto &match : fs.Glob(path)) {
		auto full = MakeAbsolute(match.path);
		auto slash = full.find_last_of('/');
		auto directory = slash == 0 ? string("/") : full.substr(0, slash);
		auto entry = directories.find(directory);
		if (entry == directories.end()) {
			bool reaches = false;
			for (auto &form : Normalize(context, directory)) {
				for (auto &closed_path : closed_paths) {
					reaches = reaches || PatternReaches(form, closed_path.path, true);
				}
			}
			entry = directories.emplace(directory, reaches).first;
		}
		if (!entry->second && !MayBeSymbolicLink(full)) {
			continue;
		}
		for (auto &form : Normalize(context, full)) {
			for (auto &closed_path : closed_paths) {
				if (PatternReaches(form, closed_path.path, true)) {
					refuse(closed_path);
				}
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
	if (type.IsNumeric() || type.IsTemporal()) {
		return;
	}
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
