cmake_minimum_required(VERSION 3.25)
project(ClangWSL VERSION 1.0.0 LANGUAGES C CXX)

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

find_package(LLVM REQUIRED CONFIG)
if(NOT LLVM_PACKAGE_VERSION MATCHES "^(21|23)\\.1\\.[0-9]+$")
    message(FATAL_ERROR "ClangWSL requires LLVM 21.1.x or 23.1.x, found ${LLVM_PACKAGE_VERSION}")
endif()
set(WSL_LLVM_SERIES "${LLVM_VERSION_MAJOR}.${LLVM_VERSION_MINOR}")
find_package(Clang ${WSL_LLVM_SERIES} REQUIRED CONFIG)
foreach(dependency IN ITEMS LLVM clang-cpp)
    if(NOT TARGET ${dependency})
        message(FATAL_ERROR "The LLVM installation is missing the ${dependency} target")
    endif()
endforeach()
find_program(WSL_CLANG_TIDY NAMES clang-tidy
    HINTS "${LLVM_TOOLS_BINARY_DIR}" NO_DEFAULT_PATH REQUIRED)
execute_process(COMMAND "${WSL_CLANG_TIDY}" --version
    OUTPUT_VARIABLE tidy_version RESULT_VARIABLE tidy_status)
string(REPLACE "." "\\." llvm_version_regex "${WSL_LLVM_SERIES}")
if(NOT tidy_status EQUAL 0 OR NOT tidy_version MATCHES "LLVM version ${llvm_version_regex}\\.[0-9]+([^0-9.]|$)")
    message(FATAL_ERROR "clang-tidy must run and match LLVM ${WSL_LLVM_SERIES}.x")
endif()

# Resolve clang-tidy symbols from the host at load time. Linking a static
# clangTidy would give the module its own registry on some platforms.
if(APPLE)
    set(tidy_nm_flags -gU -C)
else()
    set(tidy_nm_flags -D --defined-only -C)
endif()
execute_process(COMMAND "${CMAKE_NM}" ${tidy_nm_flags} "${WSL_CLANG_TIDY}"
    OUTPUT_VARIABLE tidy_symbols RESULT_VARIABLE tidy_nm_status)
if(NOT tidy_nm_status EQUAL 0)
    message(FATAL_ERROR "Could not inspect clang-tidy's exported symbols")
endif()
foreach(symbol IN ITEMS
    "Registry<clang::tidy::ClangTidyModule>::add_node"
    "clang::tidy::ClangTidyCheck::ClangTidyCheck"
    "clang::tidy::ClangTidyCheck::configurationDiag"
    "clang::tidy::ClangTidyCheck::diag"
    "clang::tidy::ClangTidyCheck::run"
    "clang::tidy::ClangTidyCheck::OptionsView::get"
    "clang::tidy::ClangTidyCheck::OptionsView::store"
    "clang::tidy::ClangTidyModule::getModuleOptions"
    "clang::tidy::ClangTidyCheckFactories::registerCheckFactory")
    string(FIND "${tidy_symbols}" "${symbol}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "clang-tidy does not export ${symbol}")
    endif()
endforeach()

find_path(WSL_CLANG_TIDY_INCLUDE_DIR clang-tidy/ClangTidyModule.h
    PATHS ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS} NO_DEFAULT_PATH REQUIRED)
foreach(dependency IN ITEMS LLVM clang-cpp)
    get_target_property(linkage ${dependency} TYPE)
    if(NOT linkage STREQUAL "SHARED_LIBRARY")
        message(FATAL_ERROR "ClangWSL requires shared ${dependency} to avoid duplicate registries")
    endif()
endforeach()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(WSL_SANITIZE "Instrument clang-wsl with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(WSL_FUZZ "Build the libFuzzer source-safety target" OFF)
if(WSL_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()
if(WSL_FUZZ AND (NOT WSL_SANITIZE OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
    message(FATAL_ERROR "WSL_FUZZ requires a Clang compiler and WSL_SANITIZE=ON")
endif()
if(WSL_FUZZ)
    add_compile_options(-fsanitize=fuzzer-no-link)
endif()

add_library(wsl_llvm_abi INTERFACE)
if(NOT LLVM_ENABLE_RTTI)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
endif()
if(NOT LLVM_ENABLE_EH)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>)
endif()
target_include_directories(wsl_llvm_abi SYSTEM INTERFACE
    "$<BUILD_INTERFACE:${LLVM_INCLUDE_DIRS}>"
    "$<BUILD_INTERFACE:${CLANG_INCLUDE_DIRS}>")
target_link_libraries(wsl_llvm_abi INTERFACE LLVM)
target_compile_features(wsl_llvm_abi INTERFACE cxx_std_20)

set(wsl_cmake_dir "${CMAKE_INSTALL_LIBDIR}/cmake/ClangWSL")
add_library(wsl_core STATIC src/Config.cpp src/Error.cpp src/Policy.cpp)
target_link_libraries(wsl_core PUBLIC wsl_llvm_abi)
target_include_directories(wsl_core PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
add_library(wsl_source STATIC src/Source.cpp)
target_link_libraries(wsl_source PUBLIC wsl_core clang-cpp)
add_library(wsl_rewrite STATIC src/Rewrite.cpp)
target_link_libraries(wsl_rewrite PUBLIC wsl_source)
add_library(wsl_ast STATIC src/Ast.cpp)
target_link_libraries(wsl_ast PUBLIC wsl_source)
find_program(WSL_CLANG NAMES clang HINTS "${LLVM_TOOLS_BINARY_DIR}" NO_DEFAULT_PATH REQUIRED)
execute_process(COMMAND "${WSL_CLANG}" -print-resource-dir
    OUTPUT_VARIABLE wsl_resource_dir OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE wsl_resource_status)
if(NOT wsl_resource_status EQUAL 0 OR NOT IS_DIRECTORY "${wsl_resource_dir}/include")
    message(FATAL_ERROR "Clang ${LLVM_PACKAGE_VERSION} resource headers are unavailable")
endif()
add_library(wsl_format STATIC src/Format.cpp)
target_link_libraries(wsl_format PUBLIC wsl_ast wsl_rewrite)
target_compile_definitions(wsl_format PRIVATE
    WSL_CLANG_PATH="${WSL_CLANG}"
    WSL_RESOURCE_DIR="${wsl_resource_dir}"
    WSL_LLVM_VERSION="${LLVM_PACKAGE_VERSION}"
    WSL_LLVM_SERIES="${WSL_LLVM_SERIES}"
    WSL_LLVM_TARGET="${LLVM_HOST_TRIPLE}"
    WSL_VERSION="${PROJECT_VERSION}"
    WSL_LLVM_RTTI="${LLVM_ENABLE_RTTI}"
    WSL_LLVM_EH="${LLVM_ENABLE_EH}")
add_executable(clang-wsl-format src/Main.cpp src/FileIO.cpp)
target_link_libraries(clang-wsl-format PRIVATE wsl_format)
install(TARGETS clang-wsl-format RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
add_library(wsl_clang_tidy MODULE src/Tidy.cpp)
set_target_properties(wsl_clang_tidy PROPERTIES OUTPUT_NAME clang-wsl-tidy)
target_include_directories(wsl_clang_tidy SYSTEM PRIVATE "${WSL_CLANG_TIDY_INCLUDE_DIR}")
target_link_libraries(wsl_clang_tidy PRIVATE wsl_ast wsl_rewrite)
if(APPLE)
    target_link_options(wsl_clang_tidy PRIVATE "LINKER:-undefined,dynamic_lookup")
endif()
install(TARGETS wsl_clang_tidy LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(TARGETS wsl_llvm_abi wsl_core wsl_source wsl_rewrite wsl_ast wsl_format
    EXPORT ClangWSLTargets)
install(DIRECTORY include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES .clang-wsl .clang-format DESTINATION "${CMAKE_INSTALL_DATADIR}/clang-wsl")
install(FILES README.md LICENSE DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(FILES docs/Integration.md docs/Rules.md DESTINATION "${CMAKE_INSTALL_DOCDIR}/docs")
install(FILES benchmarks/README.md benchmarks/run.py DESTINATION "${CMAKE_INSTALL_DOCDIR}/benchmarks")
if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    find_program(WSL_FILECHECK NAMES FileCheck HINTS "${LLVM_TOOLS_BINARY_DIR}" NO_DEFAULT_PATH REQUIRED)
    find_program(WSL_LIT NAMES llvm-lit lit HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
    add_executable(wsl_core_test tests/CoreTest.cpp)
    target_link_libraries(wsl_core_test PRIVATE wsl_core)
    add_test(NAME wsl.core COMMAND wsl_core_test)
    add_executable(wsl_source_test tests/SourceTest.cpp)
    target_link_libraries(wsl_source_test PRIVATE wsl_rewrite)
    add_test(NAME wsl.source COMMAND wsl_source_test)
    add_executable(wsl_ast_test tests/AstTest.cpp)
    target_link_libraries(wsl_ast_test PRIVATE wsl_ast wsl_rewrite)
    add_test(NAME wsl.ast COMMAND wsl_ast_test)
    add_executable(wsl_io_test tests/FileIOTest.cpp src/FileIO.cpp)
    target_include_directories(wsl_io_test PRIVATE src)
    target_link_libraries(wsl_io_test PRIVATE wsl_format)
    add_test(NAME wsl.io COMMAND wsl_io_test)
    add_test(NAME wsl.integration
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/Integration.py"
                "$<TARGET_FILE:clang-wsl-format>" "${WSL_CLANG_TIDY}"
                "$<TARGET_FILE:wsl_clang_tidy>" "${WSL_CLANG}")
    if(NOT WSL_SANITIZE)
        add_test(NAME wsl.package
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/Package.py"
                "${CMAKE_COMMAND}" "${PROJECT_BINARY_DIR}" "$<CONFIG>"
                "${LLVM_DIR}" "${Clang_DIR}" "${WSL_CLANG_TIDY}" "${WSL_CLANG}"
                "${CMAKE_INSTALL_BINDIR}/$<TARGET_FILE_NAME:clang-wsl-format>"
                "${CMAKE_INSTALL_LIBDIR}/$<TARGET_FILE_NAME:wsl_clang_tidy>")
    endif()
    add_test(NAME wsl.lit COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/RunLit.py"
        "${WSL_LIT}" -v "${PROJECT_SOURCE_DIR}/tests/lit"
        "--param=formatter=$<TARGET_FILE:clang-wsl-format>"
        "--param=tidy=${WSL_CLANG_TIDY}" "--param=plugin=$<TARGET_FILE:wsl_clang_tidy>"
        "--param=filecheck=${WSL_FILECHECK}" "--param=build=${PROJECT_BINARY_DIR}")
endif()
if(WSL_FUZZ)
    add_executable(wsl_fuzz tests/Fuzz.cpp)
    target_link_libraries(wsl_fuzz PRIVATE wsl_format)
    target_compile_options(wsl_fuzz PRIVATE -fsanitize=fuzzer)
    target_link_options(wsl_fuzz PRIVATE -fsanitize=fuzzer)
    add_test(NAME wsl.fuzz COMMAND wsl_fuzz -runs=100 -max_len=512)
endif()
install(EXPORT ClangWSLTargets NAMESPACE ClangWSL:: DESTINATION "${wsl_cmake_dir}")
configure_package_config_file(cmake/ClangWSLConfig.cmake.in
    "${PROJECT_BINARY_DIR}/ClangWSLConfig.cmake"
    INSTALL_DESTINATION "${wsl_cmake_dir}")
write_basic_package_version_file("${PROJECT_BINARY_DIR}/ClangWSLConfigVersion.cmake"
    COMPATIBILITY SameMajorVersion)
install(FILES "${PROJECT_BINARY_DIR}/ClangWSLConfig.cmake"
              "${PROJECT_BINARY_DIR}/ClangWSLConfigVersion.cmake"
        DESTINATION "${wsl_cmake_dir}")
