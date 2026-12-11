cmake_minimum_required(VERSION 3.5)

# Set extension name here
set(TARGET_NAME access_policies)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

set(CMAKE_CXX_STANDARD
    "17"
    CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(src/include)

set(EXTENSION_SOURCES
    src/common/policy_errors.cpp
    src/common/rules_listing.cpp
    src/config/policy_catalog.cpp
    src/config/policy_config.cpp
    src/config/policy_sql.cpp
    src/ducklake/ducklake_metadata.cpp
    src/enforcement/bind_wrappers.cpp
    src/enforcement/mask_binder.cpp
    src/enforcement/plan_protection.cpp
    src/enforcement/policy_enforcement.cpp
    src/enforcement/policy_guard.cpp
    src/enforcement/policy_resolver.cpp
    src/enforcement/session_state.cpp
    src/enforcement/hidden_lookups.cpp
    src/enforcement/hidden_names.cpp
    src/enforcement/hidden_renames.cpp
    src/enforcement/own_setting.cpp
    src/enforcement/statement_names.cpp
    src/enforcement/type_oids.cpp
    src/enforcement/type_strings.cpp
    src/enforcement/upstream_compat.cpp
    src/enforcement/visibility.cpp
    src/enforcement/visibility_guard.cpp
    src/extension/access_policies_extension.cpp
    src/functions/policy_functions.cpp
    src/guards/function_rules.cpp
    src/guards/setting_rules.cpp
    src/guards/path_guard.cpp
    src/guards/session_path.cpp
    src/guards/statement_guard.cpp
    src/guards/visibility_rules.cpp
    src/guards/visible_ddl.cpp)

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
