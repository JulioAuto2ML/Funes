# Tests for src/julio and the Python beside it (publishing/, scripts/). Added
# from tests/CMakeLists.txt, so `cd build && ctest` runs them with the rest.
#
# Each test links funes_core and compiles the extension source it exercises
# directly, the same way the core's test_meta_tools compiles in
# http_tool_runtime.cpp: these sources are not in the library.
set(EXT_SRC ${CMAKE_SOURCE_DIR}/src/julio)
set(EXT_INCLUDES ${EXT_SRC} ${CMAKE_SOURCE_DIR}/src/core/tools)

function(julio_test name)   # julio_test(<name> <extension sources...>)
    add_executable(test_${name} test_${name}.cpp ${ARGN})
    target_include_directories(test_${name} PRIVATE ${EXT_INCLUDES})
    target_link_libraries(test_${name} PRIVATE funes_core)
    # From this repository's root: several cases load publications/*.yaml and
    # pipelines/*.yaml, the configs the live agents actually run on.
    add_test(NAME julio_${name} COMMAND test_${name}
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
endfunction()

julio_test(publication      ${EXT_SRC}/publication.cpp)
julio_test(pipeline         ${EXT_SRC}/pipeline.cpp)
julio_test(structured_tools ${EXT_SRC}/pipeline.cpp ${EXT_SRC}/structured.cpp)
julio_test(merge_rankings   ${EXT_SRC}/rankings.cpp)
julio_test(issue            ${EXT_SRC}/issue.cpp ${EXT_SRC}/publication.cpp)
julio_test(harvest          ${EXT_SRC}/harvest.cpp ${EXT_SRC}/publication.cpp)

# publishing/ (Python). publish_newsletter.py decides whether mail goes out, so
# its suite runs under the same ctest; --self-test is its own entry point into
# publishing/tests/, one set of assertions for CI and the sending host alike.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME julio_publishing
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/publishing/publish_newsletter.py --self-test)
    # scripts/ (Python). Where whatsapp_autoresponder.py looks for its config
    # is the kind of thing that breaks silently on a move, so it is pinned by
    # tests rather than by a comment. scripts/tests/ also holds the guardian's
    # suite (self-healing H1): what an undo restores, against a real checkout.
    add_test(NAME julio_autoresponder
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/scripts/whatsapp_autoresponder.py --self-test)
    # The sysadmin agent's scripts (scriptlib/, OS plan phase 7): prune_backups
    # deletes things, so what it deletes is pinned here.
    add_test(NAME scriptlib_sysadmin
             COMMAND ${Python3_EXECUTABLE} -m unittest scriptlib/tests/test_sysadmin.py
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    # The self-healing probes (H0, src/core/probes.h): what each check says in
    # the cases the incidents came from — an expired token, posts that did not
    # go out, no internet.
    add_test(NAME scriptlib_probes
             COMMAND ${Python3_EXECUTABLE} -m unittest scriptlib/tests/test_probes.py
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    # The model watchdog (7.25.3): when it starts the model, and above all when
    # it must not (a run_images swap, a full GPU, a pause, a restart loop).
    add_test(NAME scripts_llm_watchdog
             COMMAND ${Python3_EXECUTABLE} -m unittest scripts.tests.test_llm_watchdog
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    # retry_post (7.23): one slot of one publication, nothing else accepted.
    add_test(NAME scriptlib_retry_post
             COMMAND ${Python3_EXECUTABLE} -m unittest scriptlib/tests/test_retry_post.py
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
else()
    message(STATUS "python3 not found — skipping the publishing/ tests")
endif()
