cmake_minimum_required(VERSION 3.25)

project(mim-lsp VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Choose the type of build." FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${CMAKE_INSTALL_LIBDIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${CMAKE_INSTALL_LIBDIR}")

option(MIM_LSP_BUILD_TESTS "If ON, build the mim-lsp test suite." ON)
option(MIM_LSP_BUILD_BENCH "If ON, build the mim-lsp benchmark." OFF)
set(MIM_SOURCE_DIR "" CACHE PATH "Path to MimIR source tree for mim-lsp-bench --real.")

if(WIN32)
    add_compile_definitions(NOMINMAX)
endif()

find_package(mim CONFIG REQUIRED)

add_subdirectory(submodules/lsp-framework EXCLUDE_FROM_ALL)

if(NOT WIN32)
    add_compile_options(-Wall -Wextra)
endif()

add_executable(mim-lsp
    src/main.cpp
    src/server.cpp
    src/compiler.cpp
)
target_compile_definitions(mim-lsp PRIVATE MIM_LSP_VERSION="${PROJECT_VERSION}")
target_link_libraries(mim-lsp PRIVATE mim::libmim lsp)

file(RELATIVE_PATH MIM_LSP_REL_LIBDIR "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_LIBDIR}")
if(APPLE)
    set(MIM_LSP_INSTALL_RPATH "@loader_path/${MIM_LSP_REL_LIBDIR}")
else()
    set(MIM_LSP_INSTALL_RPATH "$ORIGIN/${MIM_LSP_REL_LIBDIR}")
endif()
set_target_properties(mim-lsp PROPERTIES
    INSTALL_RPATH "${MIM_LSP_INSTALL_RPATH}"
    INSTALL_RPATH_USE_LINK_PATH TRUE
)
install(TARGETS mim-lsp RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

get_target_property(MIM_LSP_LIBRARY_TYPE lsp TYPE)
if(MIM_LSP_LIBRARY_TYPE STREQUAL "SHARED_LIBRARY")
    install(TARGETS lsp
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()

if(MIM_LSP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(test)
endif()

if(MIM_LSP_BUILD_BENCH)
    add_executable(mim-lsp-bench src/bench.cpp)
    target_link_libraries(mim-lsp-bench PRIVATE mim::libmim lsp)
    target_compile_definitions(mim-lsp-bench PRIVATE
        MIM_LSP_PATH="$<TARGET_FILE:mim-lsp>"
        MIM_SOURCE_DIR="${MIM_SOURCE_DIR}"
    )
    add_dependencies(mim-lsp-bench mim-lsp)
endif()
