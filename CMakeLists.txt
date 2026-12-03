cmake_minimum_required(VERSION 3.20)
project(crdtcxx VERSION 0.15.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(crdtcxx
    src/codec.cxx
    src/doc.cxx
    src/error.cxx
    src/presence.cxx
    src/snapshot_codec.cxx
    src/sync_session.cxx
)
target_include_directories(crdtcxx PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
# The public headers need C++20 (concepts, defaulted
# comparisons); propagate that to consumers so linking
# crdtcxx::crdtcxx is enough, with no standard setup of
# their own.
target_compile_features(crdtcxx PUBLIC cxx_std_20)
# The namespaced name is what consumers link, in the build tree
# (FetchContent) and after install (find_package) alike.
add_library(crdtcxx::crdtcxx ALIAS crdtcxx)

if(MSVC)
    target_compile_options(crdtcxx PRIVATE /W4 /WX)
else()
    target_compile_options(crdtcxx PRIVATE -Wall -Wextra -Werror)
endif()

# Tests, examples, and benchmarks build by default only when
# crdtcxx is the top-level project; a consumer embedding it with
# FetchContent or add_subdirectory gets just the library.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CRDTCXX_TOP_LEVEL ON)
else()
    set(CRDTCXX_TOP_LEVEL OFF)
endif()
option(CRDTCXX_BUILD_TESTS "Build crdtcxx tests" ${CRDTCXX_TOP_LEVEL})
option(CRDTCXX_BUILD_EXAMPLES "Build crdtcxx examples" ${CRDTCXX_TOP_LEVEL})
option(CRDTCXX_BUILD_BENCHMARKS "Build crdtcxx benchmarks" ${CRDTCXX_TOP_LEVEL})
option(CRDTCXX_INSTALL "Generate crdtcxx install rules" ${CRDTCXX_TOP_LEVEL})
option(CRDTCXX_FUZZING "Build libFuzzer targets (clang with libFuzzer only)" OFF)
option(CRDTCXX_NO_TEXT "Exclude the text subsystem (API absent; text ops and snapshot text nodes are rejected)" OFF)
option(CRDTCXX_NO_COUNTER "Exclude the counter subsystem (API absent; counter ops and snapshot counter nodes are rejected)" OFF)

if(CRDTCXX_NO_TEXT)
    target_compile_definitions(crdtcxx PUBLIC CRDTCXX_NO_TEXT=1)
endif()
if(CRDTCXX_NO_COUNTER)
    target_compile_definitions(crdtcxx PUBLIC CRDTCXX_NO_COUNTER=1)
endif()

# A toggled build excludes whole subsystems, so targets that
# exercise them (the main test suite, benchmarks, examples
# using the excluded APIs) cannot build. They are replaced
# below: a dedicated toggle test target, and the examples
# that only use the remaining subsystems.
set(CRDTCXX_TOGGLED OFF)
if(CRDTCXX_NO_TEXT OR CRDTCXX_NO_COUNTER)
    set(CRDTCXX_TOGGLED ON)
endif()

if(CRDTCXX_BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    # For Windows: prevent overriding the parent project's compiler/linker settings.
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    enable_testing()

    # Wall-clock regression tests scale their bounds under
    # sanitizers (an ASan/UBSan build is an order of
    # magnitude slower; the bounds exist to catch quadratic
    # regressions, which stay far above the scaled bound).
    if(CMAKE_CXX_FLAGS MATCHES "sanitize")
        add_compile_definitions(CRDTCXX_UNDER_SANITIZERS=1)
    endif()

    if(NOT CRDTCXX_TOGGLED)
    add_executable(crdtcxx_tests
        tests/test_smoke.cxx
        tests/test_doc.cxx
        tests/test_sync.cxx
        tests/test_convergence.cxx
        tests/test_malformed.cxx
        tests/test_patches.cxx
        tests/test_text.cxx
        tests/test_transaction.cxx
        tests/test_snapshot.cxx
        tests/test_undo.cxx
        tests/test_path_sugar.cxx
        tests/test_checked.cxx
        tests/test_sync_doc.cxx
        tests/test_sync_session.cxx
        tests/test_move.cxx
        tests/test_presence.cxx
    )
    find_package(Threads REQUIRED)
    target_link_libraries(crdtcxx_tests PRIVATE crdtcxx GTest::gtest_main
        Threads::Threads)
    # test_patches.cxx / test_text.cxx share the test-only UTF-8
    # helpers in tests/utf8.hxx (independent of the library's own).
    target_include_directories(crdtcxx_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    if(MSVC)
        target_compile_options(crdtcxx_tests PRIVATE /W4 /WX)
    else()
        target_compile_options(crdtcxx_tests PRIVATE -Wall -Wextra -Werror)
    endif()
    include(GoogleTest)
    gtest_discover_tests(crdtcxx_tests)

    # Regression tests: one file per bug, named NNN_Description.cxx
    # (see tests/regressions/README.md). The directory is globbed at
    # configure time, so adding a case needs only the new file.
    file(GLOB CRDTCXX_REGRESSION_FILES LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/regressions/*.cxx")
    add_executable(crdtcxx_regressions ${CRDTCXX_REGRESSION_FILES})
    target_link_libraries(crdtcxx_regressions PRIVATE crdtcxx GTest::gtest_main)
    if(MSVC)
        target_compile_options(crdtcxx_regressions PRIVATE /W4 /WX)
    else()
        target_compile_options(crdtcxx_regressions PRIVATE -Wall -Wextra -Werror)
    endif()
    gtest_discover_tests(crdtcxx_regressions)

    # Corpus replay: every fuzz seed (hex text, see fuzz/corpus/) is run
    # through the same invariants the libFuzzer harness checks, as an
    # ordinary test on every platform. The seed files are listed at
    # configure time and passed as arguments, so the runner needs no
    # directory listing.
    add_executable(crdtcxx_corpus_replay fuzz/corpus_replay.cxx)
    target_link_libraries(crdtcxx_corpus_replay PRIVATE crdtcxx)
    target_include_directories(crdtcxx_corpus_replay PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/fuzz)
    if(MSVC)
        target_compile_options(crdtcxx_corpus_replay PRIVATE /W4 /WX)
    else()
        target_compile_options(crdtcxx_corpus_replay PRIVATE -Wall -Wextra -Werror)
    endif()

    file(GLOB CRDTCXX_CORPUS_FILES LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/*")
    add_test(NAME corpus_replay
        COMMAND crdtcxx_corpus_replay decode ${CRDTCXX_CORPUS_FILES})
    file(GLOB CRDTCXX_SNAPSHOT_CORPUS_FILES LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus-snapshot/*")
    add_test(NAME corpus_replay_snapshot
        COMMAND crdtcxx_corpus_replay snapshot
            ${CRDTCXX_SNAPSHOT_CORPUS_FILES})
    file(GLOB CRDTCXX_SESSION_CORPUS_FILES LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus-session/*")
    add_test(NAME corpus_replay_session
        COMMAND crdtcxx_corpus_replay session
            ${CRDTCXX_SESSION_CORPUS_FILES})
    file(GLOB CRDTCXX_PRESENCE_CORPUS_FILES LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus-presence/*")
    add_test(NAME corpus_replay_presence
        COMMAND crdtcxx_corpus_replay presence
            ${CRDTCXX_PRESENCE_CORPUS_FILES})
    else()
    # Toggled build: the main suite exercises the excluded
    # APIs, so it is replaced by the toggle boundary tests.
    add_executable(crdtcxx_toggle_tests tests/test_toggles.cxx)
    find_package(Threads REQUIRED)
    target_link_libraries(crdtcxx_toggle_tests PRIVATE crdtcxx
        GTest::gtest_main Threads::Threads)
    if(MSVC)
        target_compile_options(crdtcxx_toggle_tests PRIVATE /W4 /WX)
    else()
        target_compile_options(crdtcxx_toggle_tests PRIVATE
            -Wall -Wextra -Werror)
    endif()
    include(GoogleTest)
    gtest_discover_tests(crdtcxx_toggle_tests)
    endif()
endif()

if(CRDTCXX_BUILD_EXAMPLES)
    # The demo and several examples use the counter API, and
    # the text example uses the text API; each is built only
    # when its subsystem is present.
    if(NOT CRDTCXX_NO_COUNTER)
    add_executable(crdtcxx_demo examples/demo.cxx)
    target_link_libraries(crdtcxx_demo PRIVATE crdtcxx)
    if(MSVC)
        target_compile_options(crdtcxx_demo PRIVATE /W4 /WX)
    else()
        target_compile_options(crdtcxx_demo PRIVATE -Wall -Wextra -Werror)
    endif()
    if(CRDTCXX_BUILD_TESTS)
        add_test(NAME demo COMMAND crdtcxx_demo)
    endif()
    endif()

    # One small example per feature (see examples/). Each is its own
    # executable and, when tests are on, its own ctest entry, so an
    # example that stops compiling or running fails the suite.
    set(CRDTCXX_EXAMPLES list transaction sync undo todo checked
        move presence allocator)
    if(NOT CRDTCXX_NO_COUNTER)
        list(APPEND CRDTCXX_EXAMPLES basic counter fluent patches
            paths snapshot sync_doc sync_session)
    endif()
    if(NOT CRDTCXX_NO_TEXT)
        list(APPEND CRDTCXX_EXAMPLES text)
    endif()
    foreach(CRDTCXX_EXAMPLE ${CRDTCXX_EXAMPLES})
        add_executable(crdtcxx_example_${CRDTCXX_EXAMPLE}
            examples/${CRDTCXX_EXAMPLE}.cxx)
        target_link_libraries(crdtcxx_example_${CRDTCXX_EXAMPLE}
            PRIVATE crdtcxx)
        if(MSVC)
            target_compile_options(crdtcxx_example_${CRDTCXX_EXAMPLE}
                PRIVATE /W4 /WX)
        else()
            target_compile_options(crdtcxx_example_${CRDTCXX_EXAMPLE}
                PRIVATE -Wall -Wextra -Werror)
        endif()
        if(CRDTCXX_BUILD_TESTS)
            add_test(NAME example_${CRDTCXX_EXAMPLE}
                COMMAND crdtcxx_example_${CRDTCXX_EXAMPLE})
        endif()
    endforeach()
    if(NOT CRDTCXX_NO_COUNTER)
        find_package(Threads REQUIRED)
        target_link_libraries(crdtcxx_example_sync_doc PRIVATE Threads::Threads)
    endif()
endif()

if(CRDTCXX_BUILD_BENCHMARKS AND NOT CRDTCXX_TOGGLED)
    include(FetchContent)
    FetchContent_Declare(
        googlebenchmark
        URL https://github.com/google/benchmark/archive/refs/tags/v1.8.3.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    # Benchmarks ship their own tests; we only want the library.
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googlebenchmark)

    add_executable(crdtcxx_bench bench/bench.cxx)
    target_link_libraries(crdtcxx_bench PRIVATE crdtcxx benchmark::benchmark)
    # BM_CodecDecode calls the internal decoder directly, so the bench
    # needs the src/ headers (internal.hxx) like the fuzz targets do.
    target_include_directories(crdtcxx_bench PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(MSVC)
        target_compile_options(crdtcxx_bench PRIVATE /W4 /WX)
    else()
        target_compile_options(crdtcxx_bench PRIVATE -Wall -Wextra -Werror)
    endif()

    add_executable(crdtcxx_memory bench/memory.cxx)
    target_link_libraries(crdtcxx_memory PRIVATE crdtcxx)
    if(WIN32)
        # GetProcessMemoryInfo lives in psapi.
        target_link_libraries(crdtcxx_memory PRIVATE psapi)
    endif()
    if(MSVC)
        target_compile_options(crdtcxx_memory PRIVATE /W4 /WX)
    else()
        target_compile_options(crdtcxx_memory PRIVATE -Wall -Wextra -Werror)
    endif()
endif()

if(CRDTCXX_FUZZING)
    # Apple Clang ships no libFuzzer, MSVC has none, and GCC has none:
    # a live fuzzer is only practical on Linux CI with clang.
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "CRDTCXX_FUZZING requires clang with libFuzzer")
    endif()

    # Instrument the library itself: the fuzzer needs ASan and coverage
    # instrumentation of the code under test.
    target_compile_options(crdtcxx PRIVATE -fsanitize=fuzzer,address)
    target_link_options(crdtcxx INTERFACE -fsanitize=address)

    foreach(CRDTCXX_FUZZ_TARGET fuzz_decode fuzz_snapshot fuzz_session fuzz_presence)
        add_executable(${CRDTCXX_FUZZ_TARGET}
            fuzz/${CRDTCXX_FUZZ_TARGET}.cxx)
        target_link_libraries(${CRDTCXX_FUZZ_TARGET} PRIVATE crdtcxx)
        target_compile_options(${CRDTCXX_FUZZ_TARGET} PRIVATE
            -Wall -Wextra -Werror -fsanitize=fuzzer,address)
        target_link_options(${CRDTCXX_FUZZ_TARGET} PRIVATE
            -fsanitize=fuzzer,address)
    endforeach()
endif()

if(CRDTCXX_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    install(TARGETS crdtcxx EXPORT crdtcxxTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

    set(CRDTCXX_CONFIG_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/crdtcxx)
    install(EXPORT crdtcxxTargets
        FILE crdtcxxTargets.cmake
        NAMESPACE crdtcxx::
        DESTINATION ${CRDTCXX_CONFIG_DIR})
    configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/crdtcxxConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/crdtcxxConfig.cmake
        INSTALL_DESTINATION ${CRDTCXX_CONFIG_DIR})
    # 0.x releases may break the API between minors, so a version
    # request matches only within the same minor.
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/crdtcxxConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMinorVersion)
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/crdtcxxConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/crdtcxxConfigVersion.cmake
        DESTINATION ${CRDTCXX_CONFIG_DIR})
endif()
