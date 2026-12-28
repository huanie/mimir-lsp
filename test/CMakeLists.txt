include(FetchContent)

set(DOCTEST_NO_INSTALL ON CACHE BOOL "" FORCE)
set(DOCTEST_WITH_MAIN_IN_STATIC_LIB OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG v2.5.3
    GIT_SHALLOW TRUE
    FIND_PACKAGE_ARGS NAMES doctest
)
FetchContent_MakeAvailable(doctest)

add_executable(mim-lsp-test lsp.cpp)
target_link_libraries(mim-lsp-test
    PRIVATE
        doctest::doctest
        mim::libmim
        lsp
)
target_compile_definitions(mim-lsp-test
    PRIVATE
        MIM_LSP_PATH="$<TARGET_FILE:mim-lsp>"
)
add_dependencies(mim-lsp-test mim-lsp)

add_test(NAME mim-lsp-test COMMAND mim-lsp-test)
set_tests_properties(mim-lsp-test PROPERTIES ENVIRONMENT "CLICOLOR_FORCE=1")
