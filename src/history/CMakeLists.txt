add_library(loom_ai_sqlite STATIC ../../third_party/sqlite/sqlite3.c)
target_compile_definitions(loom_ai_sqlite PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_DQS=0 SQLITE_ENABLE_FTS5)
target_include_directories(loom_ai_sqlite PUBLIC ../../third_party/sqlite)

add_library(loom_ai_history STATIC history_store.cpp history_store.hpp workspace_review_metadata.cpp)
target_include_directories(loom_ai_history PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(loom_ai_history PUBLIC Qt5::Core LoomAi::Contracts PRIVATE loom_ai_sqlite)
target_compile_features(loom_ai_history PUBLIC cxx_std_17)

if(BUILD_TESTING)
    add_subdirectory(../../tests/history "${CMAKE_CURRENT_BINARY_DIR}/tests")
endif()
