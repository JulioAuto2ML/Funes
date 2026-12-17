cmake_minimum_required(VERSION 3.14)
project(Funes VERSION 7.36.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# The funes binary lands in <project_root>/bin/ so it can find ./ui and ./agents
# relative to the project root when run from there.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

# OpenSSL — needed by httplib for HTTPS (cloud LLM APIs, web_search, web_fetch).
# Install: sudo apt-get install -y libssl-dev
find_package(OpenSSL REQUIRED)

# yaml-cpp — agent definition files.
# Install: sudo apt-get install -y libyaml-cpp-dev
find_library(YAML_CPP_LIB yaml-cpp REQUIRED)

# ── SQLite + sqlite-vec (vendored, public domain / Apache-2.0) ────────────────
# Compiled together as one static lib. SQLITE_CORE lets sqlite-vec register as
# a statically linked extension via sqlite3_vec_init() instead of a loadable .so.
add_library(funes_sqlite STATIC
    third-party/sqlite/sqlite3.c
    third-party/sqlite-vec/sqlite-vec.c
)
target_include_directories(funes_sqlite PUBLIC
    third-party/sqlite
    third-party/sqlite-vec
)
# PUBLIC: sqlite-vec.h includes sqlite3ext.h, which expands to extension-shim
# macros unless SQLITE_CORE is defined in the including TU as well.
# SQLITE_CORE: lets sqlite-vec register statically (see above).
# SQLITE_ENABLE_FTS5: the amalgamation ships FTS5 but compiles it out by
# default. memories_fts (5.0) is how recall reaches a memory by its terms when
# the embedding of the query doesn't resemble it; without this the table
# creation fails and memory.cpp degrades to 4.x behaviour at runtime.
target_compile_definitions(funes_sqlite PUBLIC SQLITE_CORE SQLITE_ENABLE_FTS5)
target_link_libraries(funes_sqlite PUBLIC ${CMAKE_DL_LIBS} m)

# ── cpp-mcp (vendored, MIT) ───────────────────────────────────────────────────
# Provides the MCP client (external tool servers), plus httplib.h and json.hpp.
#
# IMPORTANT: CPPHTTPLIB_OPENSSL_SUPPORT must be defined for ALL translation
# units that include httplib.h. If any TU compiles httplib with OpenSSL and
# another without, httplib::Client has different class layouts → ODR violation
# → heap corruption at runtime. It's PUBLIC on this target so it propagates to
# everything that links mcp.
set(CPP_MCP_DIR ${CMAKE_SOURCE_DIR}/third-party/cpp-mcp)

add_library(mcp STATIC
    ${CPP_MCP_DIR}/src/mcp_message.cpp
    ${CPP_MCP_DIR}/src/mcp_resource.cpp
    ${CPP_MCP_DIR}/src/mcp_server.cpp
    ${CPP_MCP_DIR}/src/mcp_tool.cpp
    ${CPP_MCP_DIR}/src/mcp_sse_client.cpp
    ${CPP_MCP_DIR}/src/mcp_stdio_client.cpp
)
target_include_directories(mcp PUBLIC
    ${CPP_MCP_DIR}/include
    ${CPP_MCP_DIR}/common
)
target_compile_definitions(mcp PUBLIC CPPHTTPLIB_OPENSSL_SUPPORT)
target_link_libraries(mcp PUBLIC
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
)

# ── funes core library ────────────────────────────────────────────────────────
add_library(funes_core STATIC
    src/core/llm_client.cpp
    src/core/agent_config.cpp
    src/core/mcp_http_client.cpp
    src/core/agent_roster.cpp
    src/core/script_library.cpp
    src/core/context_compressor.cpp
    src/core/context_budget.cpp
    src/core/completion_contract.cpp
    src/core/answer_schema.cpp
    src/core/run_outcome.cpp
    src/core/answer_size.cpp
    src/core/cut_off_call.cpp
    src/core/tool_budget.cpp
    src/core/tool_log.cpp
    src/core/result_store.cpp
    src/core/text_utils.cpp
    src/core/auto_memory.cpp
    src/core/memory_provenance.cpp
    src/core/identifiers.cpp
    src/core/url_provenance.cpp
    src/core/fetch_gate.cpp
    src/core/memory_facts.cpp
    src/core/fact_extraction.cpp
    src/core/citation.cpp
    src/core/sd_notify.cpp
    src/core/busy_gate.cpp
    src/core/base64.cpp
    src/core/memory.cpp
    src/core/password.cpp
    src/core/permissions.cpp
    src/core/users.cpp
    src/core/cron_schedule.cpp
    src/core/cron_runner.cpp
    src/core/tools.cpp
    src/core/tools/net_guard.cpp
    src/core/tools/fs_guard.cpp
    src/core/tools/process_runner.cpp
    src/core/cgroup.cpp
    src/core/sandbox.cpp
    src/core/observe.cpp
    src/core/tools/pdf_extract.cpp
    src/core/tools/tavily.cpp
    src/core/tools/parallel_search.cpp
    src/core/tools/search_backends.cpp
    src/core/tools/page_text.cpp
    src/core/tools/web_search.cpp
    src/core/tools/web_fetch.cpp
    src/core/tools/memory_tools.cpp
    src/core/tools/result_tools.cpp
    src/core/tools/context_tools.cpp
    src/core/tools/classify_decision.cpp
    src/core/tools/introspection.cpp
    src/core/tools/tool_builder.cpp
    src/core/tools/agent_builder.cpp
    src/core/tools/file_tools.cpp
    src/core/tools/shell_tool.cpp
    src/core/tools/script_tools.cpp
    src/core/tools/delegation.cpp
    src/core/tools/cron_tool.cpp
    src/core/tools/notify_tool.cpp
    src/core/agent.cpp
    src/core/mcp_launch.cpp
    src/core/mcp_pool.cpp
    src/core/effects.cpp
    src/core/proposals.cpp
    src/core/proposal_text.cpp
    src/core/proposal_notices.cpp
    src/core/staging.cpp
    src/core/host_events.cpp
    src/core/host_sources.cpp
    src/core/host_collector.cpp
    src/core/incidents.cpp
    src/core/probes.cpp
    src/core/heal.cpp
    src/core/practice.cpp
    src/core/practice_store.cpp
    src/core/tools/practice_tools.cpp
    src/core/doctor.cpp
    src/core/guardian.cpp
    src/core/llm_maintenance.cpp
    src/core/local_peer.cpp
    src/core/tools/host_tools.cpp
    src/core/tools/incident_tools.cpp
    src/core/extension.cpp
    src/core/version.cpp
)
target_include_directories(funes_core PUBLIC src/core)
# One source of truth for the version string /api/status reports: project()
# above. It had drifted — the binary said "4.0.0" through all of 5.0. A
# generated header only version.cpp includes (version.h says why): a bump
# recompiles one file. Not a per-source COMPILE_DEFINITIONS — the Makefile
# generator writes those into the target's flags.make, which every object
# depends on.
configure_file(src/core/version_string.h.in
               ${CMAKE_BINARY_DIR}/generated/version_string.h @ONLY)
target_include_directories(funes_core PRIVATE ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(funes_core PUBLIC mcp funes_sqlite ${YAML_CPP_LIB})

# ── funes binary ──────────────────────────────────────────────────────────────
# Tools scaffolded by the `create_tool` meta-tool (see src/core/tools/tool_builder.cpp)
# land in src/core/tools/generated/ as plain .cpp files that self-register via a
# static initializer (see http_tool_runtime.h). CONFIGURE_DEPENDS means new ones
# are picked up on the next `cmake --build` without editing this file.
#
# These must be sources of the *executable*, not of funes_core: a static
# library only pulls in .o files that resolve an external symbol reference,
# and nothing calls a generated file's self-registration function directly —
# it's only reached through a function pointer recorded by its own static
# initializer. Linked via a .a, that .o would be silently dropped.
file(GLOB FUNES_GENERATED_TOOLS CONFIGURE_DEPENDS src/core/tools/generated/*.cpp)

add_executable(funes
    src/server/main.cpp
    src/server/api.cpp
    src/server/practice_api.cpp
    src/server/maint_cli.cpp
    src/server/user_cli.cpp
    src/server/local_socket.cpp
    src/core/tools/http_tool_runtime.cpp
    ${FUNES_GENERATED_TOOLS}
)
target_link_libraries(funes PRIVATE funes_core)

# ── src/julio: newsletter, VoC pipeline and their tools ──────────────────────
# Was the funes-julio extension until it was folded back in (5.2). Still
# registered through src/core/extension.h's queue, so these are sources of the
# *executable* for the same reason as the generated tools above: register.cpp is
# reached only through its static initializer, which a static library drops.
file(GLOB FUNES_JULIO_SOURCES CONFIGURE_DEPENDS src/julio/*.cpp)
target_sources(funes PRIVATE ${FUNES_JULIO_SOURCES})
target_include_directories(funes PRIVATE src/julio src/core/tools)
target_compile_definitions(funes PRIVATE FUNES_ROOT="${CMAKE_SOURCE_DIR}")
enable_testing()

# ── tests ─────────────────────────────────────────────────────────────────────
add_subdirectory(tests)
