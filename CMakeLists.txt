cmake_minimum_required(VERSION 3.18.1)

project(NativeScriptRuntimeCommon LANGUAGES CXX)

# Consumed two ways:
#  - add_subdirectory() from a runtime's build, with NS_V8_INCLUDE_DIR set. The
#    library then compiles with the runtime's CMAKE_CXX_FLAGS, which carry the
#    V8 configuration defines (pointer compression, smi size, ...). This file
#    never sets those: a mismatch with the V8 build compiles and links, then
#    corrupts heap layouts at run time.
#  - standalone with NS_RUNTIME_COMMON_HOST_TESTS=ON: only the V8-free sources,
#    plus their unit tests, on the host.

option(NS_RUNTIME_COMMON_HOST_TESTS "Build the V8-free sources and their host unit tests" OFF)
# A plain variable from an including runtime wins; at this cmake_minimum_required
# an unguarded set(CACHE) would drop it on the first configure (CMP0126).
if (NOT DEFINED NS_V8_INCLUDE_DIR)
    set(NS_V8_INCLUDE_DIR "" CACHE PATH "V8's public include directory (the one holding v8.h)")
endif ()
# libffi's headers, which must match the library the runtime links. With it the
# library has the C call core (ns/native/Interop.h, ns/native/Library.h);
# without it only the metadata reader, for a runtime that calls C its own way.
if (NOT DEFINED NS_LIBFFI_INCLUDE_DIR)
    set(NS_LIBFFI_INCLUDE_DIR "" CACHE PATH "libffi's include directory (the one holding ffi.h)")
endif ()
# Host tests only: a folder holding ada.h and ada.cpp (either runtime's vendored
# ada). With it, platform::ParseUrl is the real WHATWG parser; without it, a
# hand-written stand-in (tests/FakeUrl.cpp).
set(NS_ADA_DIR "" CACHE PATH "ada's folder, for the host tests' URL parser")
# Host tests only, opt-in and never in CI: the folder of V8's static libraries
# (every .a in it is linked). With it and NS_V8_INCLUDE_DIR, the whole core is
# built and tests/v8 runs it against real V8. NS_V8_DEFINES carries the
# configuration defines those libraries were built with. To use iOS's Mac
# Catalyst libraries on an Apple silicon Mac:
#   cmake -S . -B build-v8 -G Ninja -DNS_RUNTIME_COMMON_HOST_TESTS=ON \
#     -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++ \
#     -DNS_V8_INCLUDE_DIR=<ios>/NativeScript/include \
#     -DNS_V8_LIB_DIR=<ios>/NativeScript/lib/arm64-maccatalyst \
#     -DNS_LIBFFI_INCLUDE_DIR=<ios>/NativeScript/include/libffi/arm64 \
#     -DCMAKE_CXX_FLAGS="-target arm64-apple-ios17.0-macabi -fsanitize=address" \
#     -DCMAKE_EXE_LINKER_FLAGS="-target arm64-apple-ios17.0-macabi -fsanitize=address -framework CoreFoundation"
#   cmake --build build-v8 && ctest --test-dir build-v8 --output-on-failure
# (-fsanitize=thread for TSan.)
set(NS_V8_LIB_DIR "" CACHE PATH "V8's static libraries, for the V8-linked host tests")
set(NS_V8_DEFINES "" CACHE STRING "V8's configuration defines, for the V8-linked host tests")

# The core sees its own headers and V8's, nothing from the including runtime.
# Directory include paths are inherited by add_subdirectory(), and a runtime's
# source tree on the path would let a core file pick up a platform header
# with the same name.
set_property(DIRECTORY PROPERTY INCLUDE_DIRECTORIES "")

set(NS_RUNTIME_COMMON_V8_FREE_SOURCES
        src/Base64.cpp
        src/IsolateStateBag.cpp
        src/RuntimeLiveness.cpp
        src/Thread.cpp
        src/Trace.cpp
        src/Utf8.cpp
        src/V8Flags.cpp
        src/http/Canonicalize.cpp
        src/http/HostClass.cpp
        src/http/ModuleFetch.cpp
        src/http/ModuleResponse.cpp
        src/http/RemoteModuleAllowlist.cpp
        src/loader/CodeCache.cpp
        src/loader/CompilePool.cpp
        src/loader/EvaluationPolicy.cpp
        src/loader/ImportMap.cpp
        src/loader/ModuleIdentity.cpp
        src/loader/PackageJson.cpp
        src/loader/RequireResolver.cpp
        src/loader/Resolver.cpp
        src/native/MetadataFile.cpp
        src/native/Types.cpp
)

set(NS_RUNTIME_COMMON_V8_SOURCES
        src/Base64Binding.cpp
        src/HeaderCheck.cpp
        src/JsError.cpp
        src/Loop.cpp
        src/V8Helpers.cpp
        src/loader/Boot.cpp
        src/loader/CodeCacheQueue.cpp
        src/loader/CommonJs.cpp
        src/loader/CommonJsModule.cpp
        src/loader/Evaluate.cpp
        src/loader/FileCompile.cpp
        src/loader/GraphLoad.cpp
        src/loader/ImportMapParse.cpp
        src/loader/JsonModule.cpp
        src/loader/LoaderState.cpp
        src/loader/ModuleImport.cpp
        src/loader/ModuleRegistry.cpp
        src/loader/NsModuleBinding.cpp
        src/loader/RequireEsm.cpp
)

# Needs libffi as well as V8.
set(NS_RUNTIME_COMMON_FFI_SOURCES
        src/native/Call.cpp
        src/native/CallInterface.cpp
        src/native/Callback.cpp
        src/native/Interop.cpp
        src/native/Library.cpp
        src/native/Marshal.cpp
        src/native/Memory.cpp
        src/native/NativeState.cpp
        src/native/Pointer.cpp
        src/native/Record.cpp
        src/native/Reference.cpp
)

# Written to the stricter of the two runtimes, so code that builds here builds
# in both.
set(NS_RUNTIME_COMMON_WARNINGS
        -Wall
        -Werror
        -Wshorten-64-to-32
        -Wdeprecated-declarations
)
# Both runtimes build without RTTI. Catching a thrown type still works: the
# compiler emits type info for every type that is thrown.
set(NS_RUNTIME_COMMON_FLAGS ${NS_RUNTIME_COMMON_WARNINGS} -fno-rtti)

if (NS_RUNTIME_COMMON_HOST_TESTS)
    add_library(ns_runtime_common STATIC ${NS_RUNTIME_COMMON_V8_FREE_SOURCES})
else ()
    if (NOT NS_V8_INCLUDE_DIR)
        message(FATAL_ERROR "runtime-common: set NS_V8_INCLUDE_DIR to V8's include directory")
    endif ()
    add_library(ns_runtime_common STATIC
            ${NS_RUNTIME_COMMON_V8_FREE_SOURCES}
            ${NS_RUNTIME_COMMON_V8_SOURCES})
    # PRIVATE: the including runtime already has V8 on its own path, and a
    # propagated SYSTEM entry would turn that path into -isystem for every
    # runtime source.
    target_include_directories(ns_runtime_common SYSTEM PRIVATE ${NS_V8_INCLUDE_DIR})
    # Attribute-only switches in V8's headers; they change no layout.
    target_compile_definitions(ns_runtime_common PRIVATE
            V8_DEPRECATION_WARNINGS=1
            V8_IMMINENT_DEPRECATION_WARNINGS=1)
    if (NS_LIBFFI_INCLUDE_DIR)
        target_sources(ns_runtime_common PRIVATE ${NS_RUNTIME_COMMON_FFI_SOURCES})
        target_include_directories(ns_runtime_common SYSTEM PRIVATE ${NS_LIBFFI_INCLUDE_DIR})
    endif ()
endif ()

target_include_directories(ns_runtime_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(ns_runtime_common PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(ns_runtime_common PRIVATE cxx_std_20)
set_target_properties(ns_runtime_common PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(ns_runtime_common PRIVATE ${NS_RUNTIME_COMMON_FLAGS})

if (NS_RUNTIME_COMMON_HOST_TESTS)
    enable_testing()
    find_package(Threads REQUIRED)
    # The core resolves its platform functions (ns/Platform.h) at the final
    # link; tests/FakePlatform.cpp stands in for a runtime's.
    set(NS_RUNTIME_COMMON_TESTS
            Base64Test
            CodeCacheTest
            CompilePoolTest
            EvaluationPolicyTest
            FoundationTest
            HttpFetchTest
            HttpPolicyTest
            ImportMapTest
            ModuleIdentityTest
            ModuleRegistryTest
            NativeMetadataTest
            PackageJsonTest
            RequireResolverTest
            ResolverTest
    )
    if (NS_ADA_DIR)
        add_library(ns_test_url STATIC tests/AdaUrl.cpp ${NS_ADA_DIR}/ada.cpp)
        target_include_directories(ns_test_url SYSTEM PRIVATE ${NS_ADA_DIR})
        target_include_directories(ns_test_url PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    else ()
        add_library(ns_test_url STATIC tests/FakeUrl.cpp)
        target_include_directories(ns_test_url PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_compile_options(ns_test_url PRIVATE ${NS_RUNTIME_COMMON_FLAGS})
    endif ()
    target_compile_features(ns_test_url PRIVATE cxx_std_20)
    foreach (test ${NS_RUNTIME_COMMON_TESTS})
        add_executable(${test} tests/${test}.cpp tests/FakePlatform.cpp)
        target_link_libraries(${test} PRIVATE ns_runtime_common ns_test_url Threads::Threads)
        target_include_directories(${test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_features(${test} PRIVATE cxx_std_20)
        set_target_properties(${test} PROPERTIES CXX_EXTENSIONS OFF)
        target_compile_options(${test} PRIVATE ${NS_RUNTIME_COMMON_FLAGS})
        if (NS_ADA_DIR)
            # Expectations that depend on the parser's own allocations.
            target_compile_definitions(${test} PRIVATE NS_TEST_URL_PARSER_ADA=1)
        endif ()
        add_test(NAME ${test} COMMAND ${test})
    endforeach ()
    target_compile_definitions(NativeMetadataTest PRIVATE
            NS_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests")

    if (NS_V8_LIB_DIR)
        if (NOT NS_V8_INCLUDE_DIR)
            message(FATAL_ERROR "runtime-common: NS_V8_LIB_DIR needs NS_V8_INCLUDE_DIR")
        endif ()
        file(GLOB NS_V8_LIBS ${NS_V8_LIB_DIR}/*.a)
        add_library(ns_runtime_common_v8 STATIC
                ${NS_RUNTIME_COMMON_V8_FREE_SOURCES}
                ${NS_RUNTIME_COMMON_V8_SOURCES}
                tests/FakePlatform.cpp
                tests/v8/V8Host.cpp)
        target_include_directories(ns_runtime_common_v8 SYSTEM PUBLIC ${NS_V8_INCLUDE_DIR})
        target_include_directories(ns_runtime_common_v8 PUBLIC
                ${CMAKE_CURRENT_SOURCE_DIR}/include
                ${CMAKE_CURRENT_SOURCE_DIR}/src
                ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        target_compile_definitions(ns_runtime_common_v8 PUBLIC ${NS_V8_DEFINES})
        target_compile_features(ns_runtime_common_v8 PUBLIC cxx_std_20)
        set_target_properties(ns_runtime_common_v8 PROPERTIES CXX_EXTENSIONS OFF)
        target_compile_options(ns_runtime_common_v8 PRIVATE ${NS_RUNTIME_COMMON_FLAGS})
        target_link_libraries(ns_runtime_common_v8 PUBLIC ns_test_url ${NS_V8_LIBS} Threads::Threads)
        set(NS_RUNTIME_COMMON_V8_TESTS
                CommonJsCompileTest
                CommonJsTest
                EvaluateTest
                LoaderHostTest
                ModuleImportTest
                RequireTest
        )
        if (NS_LIBFFI_INCLUDE_DIR)
            # libffi itself is one of NS_V8_LIBS.
            target_sources(ns_runtime_common_v8 PRIVATE
                    ${NS_RUNTIME_COMMON_FFI_SOURCES})
            target_include_directories(ns_runtime_common_v8 SYSTEM PRIVATE ${NS_LIBFFI_INCLUDE_DIR})
            list(APPEND NS_RUNTIME_COMMON_V8_TESTS NativeCallTest)
        endif ()
        foreach (test ${NS_RUNTIME_COMMON_V8_TESTS})
            add_executable(${test} tests/v8/${test}.cpp)
            target_link_libraries(${test} PRIVATE ns_runtime_common_v8)
            set_target_properties(${test} PROPERTIES CXX_EXTENSIONS OFF)
            target_compile_options(${test} PRIVATE ${NS_RUNTIME_COMMON_FLAGS})
            add_test(NAME ${test} COMMAND ${test})
        endforeach ()
        if (NS_LIBFFI_INCLUDE_DIR)
            add_library(calls SHARED tests/native/calls.cpp)
            target_compile_features(calls PRIVATE cxx_std_20)
            add_dependencies(NativeCallTest calls)
            target_compile_definitions(NativeCallTest PRIVATE
                    NS_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/native"
                    NS_TEST_CALLS_LIBRARY="$<TARGET_FILE:calls>")
        endif ()
        # Teardown with the loop stopped before loader::Quiesce, under a heap
        # small enough that background compiles wait on the isolate for GCs.
        add_test(NAME LoaderHostTestShutdownFirst
                COMMAND LoaderHostTest s11,s2 3 4 "--jitless --no-lazy --max-old-space-size=9")
        set_tests_properties(LoaderHostTestShutdownFirst PROPERTIES
                ENVIRONMENT HOST_SHUTDOWN_FIRST=1 TIMEOUT 120)
    endif ()
endif ()
