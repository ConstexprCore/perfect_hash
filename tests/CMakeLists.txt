include(FetchContent)

FetchContent_Declare(
    doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG v2.4.12
)
FetchContent_MakeAvailable(doctest)

add_executable(phf_tests
    main.cpp
    test_perfect_hash_set.cpp
    test_perfect_hash_map.cpp
    test_url_protocols.cpp
    test_http_methods.cpp
    test_edge_cases.cpp
    test_wide.cpp
    test_benchmark_inputs.cpp
    test_simd_review.cpp
    test_classic_review.cpp
    test_page_edges.cpp
    test_key_length.cpp
    test_value_scan_retry.cpp
)

target_link_libraries(phf_tests PRIVATE
    ConstexprCore::perfect_hash
    doctest::doctest
)

target_compile_options(phf_tests PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
    $<$<CXX_COMPILER_ID:GNU>:-fconstexpr-ops-limit=1000000000>
    $<$<CXX_COMPILER_ID:Clang,AppleClang>:-fconstexpr-steps=1000000000>
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /constexpr:steps1000000000>
)

include(${doctest_SOURCE_DIR}/scripts/cmake/doctest.cmake)
doctest_discover_tests(phf_tests)

# Changing the position budget changes the container layout. Keep each
# configuration in its own executable to avoid mixing incompatible types.
foreach(position_budget IN ITEMS 1 2)
    set(position_target phf_positions_${position_budget}_tests)
    add_executable(${position_target} main.cpp test_classic_review.cpp)
    target_link_libraries(${position_target} PRIVATE
        ConstexprCore::perfect_hash doctest::doctest)
    target_compile_definitions(${position_target} PRIVATE
        CONSTEXPRCORE_MAX_POSITIONS=${position_budget})
    target_compile_options(${position_target} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
        $<$<CXX_COMPILER_ID:GNU>:-fconstexpr-ops-limit=1000000000>
        $<$<CXX_COMPILER_ID:Clang,AppleClang>:-fconstexpr-steps=1000000000>
        $<$<CXX_COMPILER_ID:MSVC>:/W4 /constexpr:steps1000000000>)
    doctest_discover_tests(${position_target} TEST_PREFIX "positions_${position_budget}:")
endforeach()

# With a single value-scan attempt the generator is the first-fit search of
# v0.5.1. The retry tests then check that their key sets do fail without it.
add_executable(phf_first_fit_only_tests main.cpp test_value_scan_retry.cpp)
target_link_libraries(phf_first_fit_only_tests PRIVATE
    ConstexprCore::perfect_hash doctest::doctest)
target_compile_definitions(phf_first_fit_only_tests PRIVATE
    CONSTEXPRCORE_GPERF_VALUE_SCAN_ATTEMPTS=1)
target_compile_options(phf_first_fit_only_tests PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
    $<$<CXX_COMPILER_ID:GNU>:-fconstexpr-ops-limit=1000000000>
    $<$<CXX_COMPILER_ID:Clang,AppleClang>:-fconstexpr-steps=1000000000>
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /constexpr:steps1000000000>)
doctest_discover_tests(phf_first_fit_only_tests TEST_PREFIX "first_fit_only:")

# Separate translation units let LTO expose short literal objects after the
# lookup helpers have already been compiled and inlined once.
include(CheckIPOSupported)
check_ipo_supported(RESULT PH_TEST_IPO_SUPPORTED LANGUAGES CXX)
if(PH_TEST_IPO_SUPPORTED)
    add_executable(phf_simd_lto_smoke test_simd_lto_main.cpp test_simd_lto_lookup.cpp)
    target_link_libraries(phf_simd_lto_smoke PRIVATE ConstexprCore::perfect_hash)
    set_property(TARGET phf_simd_lto_smoke PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    add_test(NAME phf_simd_lto_smoke COMMAND phf_simd_lto_smoke)
endif()

if(PH_SINGLEHEADER_AVAILABLE)
    add_executable(phf_singleheader_smoke
        test_singleheader_smoke.cpp
    )

    target_include_directories(phf_singleheader_smoke PRIVATE
        "${PH_SINGLEHEADER_OUTPUT_DIR}"
    )

    target_compile_features(phf_singleheader_smoke PRIVATE cxx_std_23)
    target_compile_options(phf_singleheader_smoke PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
        $<$<CXX_COMPILER_ID:GNU>:-fconstexpr-ops-limit=1000000000>
        $<$<CXX_COMPILER_ID:Clang,AppleClang>:-fconstexpr-steps=1000000000>
        $<$<CXX_COMPILER_ID:MSVC>:/W4 /constexpr:steps1000000000>
    )

    add_dependencies(phf_singleheader_smoke perfect_hash_singleheader)
    add_test(NAME phf_singleheader_smoke COMMAND phf_singleheader_smoke)
endif()
