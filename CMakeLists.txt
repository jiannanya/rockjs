cmake_minimum_required(VERSION 3.25)
project(rockjs VERSION 0.2.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_library(rockjs_engine
    src/bundle/program.cpp
    src/bundle/image.cpp
    src/compiler/packed_code.cpp
    src/compiler/compiler.cpp
    src/compiler/source_text.cpp
    src/compiler/generator_range.cpp
    src/compiler/window.cpp
    src/compiler/window_bindings.cpp
    src/vm/window.cpp
    src/compiler/entry_branch.cpp
    src/vm/entry_branch.cpp
    src/compiler/leaf_code.cpp
    src/vm/field_path.cpp
    src/vm/leaf_code.cpp
    src/compiler/object_leaf.cpp
    src/compiler/fusion.cpp
    src/compiler/registers.cpp
    src/compiler/collection_loop.cpp
    src/vm/collection_loop.cpp
    src/compiler/indexed_loop.cpp
    src/compiler/indexed_read.cpp
    src/compiler/indexed_presence.cpp
    src/compiler/ordered_scan.cpp
    src/vm/ordered_scan.cpp
    src/vm/batched_loop.cpp
    src/vm/typed_store.cpp
    src/vm/data_view_batch.cpp
    src/vm/element_map.cpp
    src/vm/word_map.cpp
    src/vm/word_reduction.cpp
    src/vm/indexed_loop.cpp
    src/vm/indexed_steps.cpp
    src/vm/scatter_copy.cpp
    src/vm/indexed_read.cpp
    src/vm/indexed_presence.cpp
    src/vm/registers.cpp
    src/vm/binding_pattern.cpp
    src/compiler/numeric_leaf.cpp
    src/compiler/numeric_loop.cpp
    src/compiler/element_expression.cpp
    src/compiler/polynomial.cpp
    src/compiler/overwrite.cpp
    src/platform/file_read.cpp
    src/platform/interrupt_deadline.cpp
    src/platform/stack_budget.cpp
    src/platform/memory_account.cpp
    src/platform/transient_memory.cpp
    src/engine.cpp
    src/frontend/diagnostics.cpp
    src/frontend/lexer.cpp
    src/frontend/statement_scan.cpp
    src/frontend/parse.cpp
    src/frontend/syntax_arena.cpp
    src/runtime/array_builtins.cpp
    src/runtime/array_flatten.cpp
    src/runtime/array_from.cpp
    src/runtime/array_from_async.cpp
    src/runtime/array_edit.cpp
    src/runtime/array_sort.cpp
    src/runtime/array_iteration.cpp
    src/runtime/bigint.cpp
    src/runtime/bigint_multiply.cpp
    src/runtime/bigint_radix.cpp
    src/runtime/bigint_ops.cpp
    src/runtime/builtins.cpp
    src/runtime/calendar.cpp
    src/runtime/collection.cpp
    src/runtime/finalization.cpp
    src/runtime/set_operations.cpp
    src/runtime/promise.cpp
    src/runtime/promise_combinators.cpp
    src/runtime/date_builtins.cpp
    src/runtime/date_parser.cpp
    src/runtime/descriptor.cpp
    src/runtime/disposal.cpp
    src/runtime/function_builtins.cpp
    src/runtime/heap_usage.cpp
    src/runtime/host.cpp
    src/runtime/host_binary_json.cpp
    src/runtime/host_descriptor.cpp
    src/runtime/host_filesystem.cpp
    src/runtime/host_format.cpp
    src/runtime/host_io.cpp
    src/runtime/host_inspect.cpp
    src/runtime/host_module.cpp
    src/runtime/host_process.cpp
    src/runtime/host_signals.cpp
    src/runtime/host_terminal.cpp
    src/runtime/host_timers.cpp
    src/runtime/host_url.cpp
    src/runtime/host_workers.cpp
    src/runtime/intrinsic_families.cpp
    src/runtime/intrinsics.cpp
    src/runtime/math_extra.cpp
    src/runtime/basic_math.cpp
    src/runtime/uri.cpp
    src/runtime/iterator_helpers.cpp
    src/runtime/iterator_zip.cpp
    src/runtime/iterable_objects.cpp
    src/runtime/json.cpp
    src/runtime/json_parse.cpp
    src/runtime/number_format.cpp
    src/runtime/decimal_parse.cpp
    src/runtime/radix_format.cpp
    src/runtime/numeric_parse.cpp
    src/runtime/object_builtins.cpp
    src/runtime/shape.cpp
    src/runtime/objects.cpp
    src/runtime/property_access.cpp
    src/runtime/operators.cpp
    src/runtime/regexp_replace.cpp
    src/runtime/regexp_protocol.cpp
    src/runtime/regexp_iterator.cpp
    src/runtime/regexp_properties.cpp
    src/runtime/regexp_set.cpp
    src/runtime/regexp_unicode.cpp
    src/runtime/regexp.cpp
    src/runtime/regexp_builtins.cpp
    src/runtime/regexp_exec.cpp
    src/runtime/regexp_statics.cpp
    src/runtime/regexp_linear.cpp
    src/runtime/string_builtins.cpp
    src/runtime/string_case.cpp
    src/runtime/unicode_normalization.cpp
    src/runtime/string_legacy.cpp
    src/runtime/string_value.cpp
    src/runtime/string_split.cpp
    src/runtime/data_view.cpp
    src/runtime/proxy.cpp
    src/runtime/array_buffer.cpp
    src/runtime/buffer_bytes.cpp
    src/runtime/atomics.cpp
    src/runtime/atomic_wait.cpp
    src/runtime/typed_array.cpp
    src/runtime/typed_bulk.cpp
    src/runtime/typed_copy.cpp
    src/runtime/typed_edits.cpp
    src/runtime/typed_iteration.cpp
    src/runtime/typed_join.cpp
    src/runtime/typed_methods.cpp
    src/runtime/typed_search.cpp
    src/runtime/typed_sort.cpp
    src/runtime/uint8_text.cpp
    src/runtime/elements.cpp
    src/runtime/cell_page_pool.cpp
    src/runtime/allocation_trace.cpp
    src/runtime/error_stack.cpp
    src/runtime/value.cpp
    src/runtime/value_archive.cpp
    src/runtime/binary_json.cpp
    src/runtime/serializable_fields.cpp
    src/runtime/value_graph.cpp
    src/vm/numeric_loop.cpp
    src/vm/array_loop.cpp
    src/vm/iteration_sum.cpp
    src/vm/polynomial.cpp
    src/vm/overwrite.cpp
    src/vm/stack_frame.cpp
    src/vm/property_site.cpp
    src/vm/continuation.cpp
    src/vm/classes.cpp
    src/vm/literals.cpp
    src/vm/with_environment.cpp
    src/vm/binding_errors.cpp
    src/vm/eval.cpp
    src/vm/dynamic_code.cpp
    src/vm/module_linker.cpp
    src/vm/module_evaluation.cpp
    src/vm/module_host.cpp
    src/vm/scripts.cpp
    src/vm/agent.cpp
    src/vm/shadow_realm.cpp
    src/vm/test_agents.cpp
    src/vm/memory_report.cpp
    src/vm/machine.cpp
    src/vm/execute.cpp
)
# Parsing and realm initialization are cold once a script enters its execution loop.
set_source_files_properties(src/frontend/statement_scan.cpp src/frontend/parse.cpp src/frontend/lexer.cpp src/compiler/compiler.cpp
    src/compiler/packed_code.cpp src/compiler/source_text.cpp
    src/compiler/entry_branch.cpp src/compiler/leaf_code.cpp src/compiler/window.cpp src/compiler/window_bindings.cpp
    src/compiler/object_leaf.cpp src/compiler/fusion.cpp src/compiler/registers.cpp
    src/compiler/collection_loop.cpp src/compiler/indexed_loop.cpp src/compiler/indexed_presence.cpp src/compiler/ordered_scan.cpp
    src/compiler/numeric_leaf.cpp src/compiler/numeric_loop.cpp
    src/compiler/element_expression.cpp src/compiler/polynomial.cpp
    src/compiler/overwrite.cpp src/compiler/generator_range.cpp
    src/runtime/intrinsics.cpp src/runtime/intrinsic_families.cpp
    src/cli/main.cpp src/cli/repl.cpp src/cli/terminal_line.cpp PROPERTIES COMPILE_OPTIONS
    "$<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang,AppleClang>>:-Os>")
# Keep the general bytecode interpreter compact. Specialized plans compile separately.
set_source_files_properties(src/vm/execute.cpp PROPERTIES COMPILE_OPTIONS
    "$<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang,AppleClang>>:-Os>")
# On macOS x86-64, keep the stack dispatch loop out of ThinLTO so that
# cross-unit inlining does not increase register pressure in the interpreter.
if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND
    (CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64" OR
     (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")))
    set_source_files_properties(src/vm/stack_frame.cpp PROPERTIES COMPILE_OPTIONS
        "$<$<CONFIG:Release>:-fno-lto;-fomit-frame-pointer>")
endif()
set_source_files_properties(src/runtime/host.cpp src/runtime/host_binary_json.cpp
    src/runtime/host_descriptor.cpp src/runtime/host_filesystem.cpp
    src/runtime/host_format.cpp src/runtime/host_io.cpp src/runtime/host_inspect.cpp src/runtime/host_module.cpp
    src/runtime/host_process.cpp src/runtime/host_signals.cpp src/runtime/host_terminal.cpp src/runtime/host_timers.cpp
    src/runtime/host_url.cpp src/runtime/host_workers.cpp src/runtime/value_graph.cpp PROPERTIES COMPILE_OPTIONS
    "$<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:Clang,AppleClang>>:-Oz>")
# Numeric loops, register operations and calendar arithmetic round each ECMAScript operation.
set_source_files_properties(src/vm/indexed_loop.cpp src/vm/indexed_steps.cpp src/vm/batched_loop.cpp src/vm/numeric_loop.cpp
    src/vm/iteration_sum.cpp src/runtime/calendar.cpp src/vm/leaf_code.cpp PROPERTIES COMPILE_OPTIONS
    "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-ffp-contract=off>;$<$<CXX_COMPILER_ID:MSVC>:/fp:strict>")
# Keep shared indexed-loop dispatch small when macOS translates x86-64 code.
if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND
    (CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64" OR
     (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")))
    set_property(SOURCE src/vm/indexed_loop.cpp src/vm/indexed_steps.cpp src/vm/batched_loop.cpp
        APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Release>:-Os>")
endif()
option(ROCKJS_ENABLE_AST "Build the opt-in source AST and JavaScript bindings" OFF)
if(ROCKJS_ENABLE_AST)
    # Instantiate the source-preserving parser separately. Enabling the API
    # cannot change code generation in the ordinary parser translation unit.
    set(rockjs_ast_sources src/frontend/ast.cpp src/frontend/ast_js.cpp src/frontend/ast_scope.cpp)
    target_sources(rockjs_engine PRIVATE ${rockjs_ast_sources})
    set_source_files_properties(${rockjs_ast_sources} PROPERTIES COMPILE_OPTIONS
        "$<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang,AppleClang>>:-Os>")
endif()
option(ROCKJS_WIDE_VALUES "Use a separate tag and payload for JavaScript values" OFF)
if(ROCKJS_WIDE_VALUES)
    target_compile_definitions(rockjs_engine PRIVATE ROCKJS_WIDE_VALUES)
endif()
# The engine and its callers both instantiate the public exception types.
# Mixing RTTI modes gives GCC LTO different vtables for rockjs::Error.
# Keep the standalone Release optimization for the entire CLI and tests.
# A parent project supplies its own flags to both sides of the boundary.
if(PROJECT_IS_TOP_LEVEL)
    target_compile_options(rockjs_engine PUBLIC
        "$<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang,AppleClang>>:-fno-rtti>"
        "$<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:MSVC>>:/GR->")
endif()
target_include_directories(rockjs_engine PUBLIC include PRIVATE src)
find_package(Threads REQUIRED)
target_link_libraries(rockjs_engine PRIVATE Threads::Threads)
# Keep the optional process-wide budget in the CLI, isolated from the engine and its LTO passes.
add_library(rockjs_cli_allocator OBJECT src/cli/memory_limit.cpp)
target_include_directories(rockjs_cli_allocator PRIVATE src)
add_executable(rockjs src/cli/main.cpp src/cli/repl.cpp src/cli/terminal_line.cpp $<TARGET_OBJECTS:rockjs_cli_allocator>)
target_link_libraries(rockjs PRIVATE rockjs_engine)
target_include_directories(rockjs PRIVATE src)
if(APPLE)
    target_link_options(rockjs PRIVATE "$<$<CONFIG:Release>:LINKER:-dead_strip>"
        "$<$<CONFIG:Release>:LINKER:-exported_symbol,_main>")
endif()
option(ROCKJS_STARTUP_LAYOUT "Group startup code in macOS Release executables" ON)
set(rockjs_startup_arch "${CMAKE_OSX_ARCHITECTURES}")
if(NOT rockjs_startup_arch)
    set(rockjs_startup_arch "${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(ROCKJS_STARTUP_LAYOUT AND APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND
    rockjs_startup_arch MATCHES "^(arm64|x86_64)$")
    set(rockjs_startup_order "${CMAKE_CURRENT_SOURCE_DIR}/cmake/macos-${rockjs_startup_arch}-startup.order")
    target_link_options(rockjs PRIVATE "$<$<CONFIG:Release>:LINKER:-order_file,${rockjs_startup_order}>")
    set_property(TARGET rockjs APPEND PROPERTY LINK_DEPENDS "${rockjs_startup_order}")
endif()
include(CheckIPOSupported)
check_ipo_supported(RESULT rockjs_ipo_available LANGUAGES CXX)
if(rockjs_ipo_available)
    set_property(TARGET rockjs rockjs_engine PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()
add_executable(rockjsc src/cli/compiler_main.cpp src/cli/link_bundle.cpp)
target_link_libraries(rockjsc PRIVATE rockjs_engine)
target_include_directories(rockjsc PRIVATE src)
target_compile_definitions(rockjsc PRIVATE ROCKJS_HOST_COMPILER="${CMAKE_CXX_COMPILER}"
    ROCKJS_LIBRARY_FILE="$<TARGET_FILE_NAME:rockjs_engine>")
if(CMAKE_CXX_FLAGS MATCHES "-fsanitize=([a-z,]+)")
    target_compile_definitions(rockjsc PRIVATE ROCKJS_SANITIZERS="-fsanitize=${CMAKE_MATCH_1}")
endif()
if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
    if(BUILD_TESTING)
        if(ROCKJS_ENABLE_AST)
            add_executable(rockjs_ast_tests tests/ast_tests.cpp)
            target_link_libraries(rockjs_ast_tests PRIVATE rockjs_engine)
            add_test(NAME rockjs_ast COMMAND rockjs_ast_tests)
        endif()
        add_executable(rockjs_cell_arena_tests tests/cell_arena_tests.cpp)
        target_include_directories(rockjs_cell_arena_tests PRIVATE src)
        target_link_libraries(rockjs_cell_arena_tests PRIVATE rockjs_engine)
        add_test(NAME rockjs_cell_arena COMMAND rockjs_cell_arena_tests)
        add_executable(rockjs_deadline_tests tests/interrupt_deadline_tests.cpp)
        target_link_libraries(rockjs_deadline_tests PRIVATE rockjs_engine Threads::Threads)
        add_test(NAME rockjs_deadline COMMAND rockjs_deadline_tests)
        set_tests_properties(rockjs_deadline PROPERTIES TIMEOUT 30)
        add_executable(rockjs_runtime_tests tests/runtime_tests.cpp)
        target_link_libraries(rockjs_runtime_tests PRIVATE rockjs_engine)
        add_test(NAME rockjs_runtime COMMAND rockjs_runtime_tests)
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/host-files/编辑 时间.txt" "timestamp fixture")
        add_test(NAME rockjs_host_utimes COMMAND rockjs --std "${CMAKE_CURRENT_SOURCE_DIR}/tests/host_utimes.js")
        set_tests_properties(rockjs_host_utimes PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/host-files")
        add_executable(rockjs_runtime_perf EXCLUDE_FROM_ALL tests/runtime_perf.cpp)
        target_link_libraries(rockjs_runtime_perf PRIVATE rockjs_engine)
    endif()
endif()
install(TARGETS rockjs rockjsc rockjs_engine)
install(DIRECTORY include/ DESTINATION include PATTERN "ast.hpp" EXCLUDE)
if(ROCKJS_ENABLE_AST)
    install(FILES include/rockjs/ast.hpp DESTINATION include/rockjs)
endif()
