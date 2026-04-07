cmake_minimum_required(VERSION 3.16)
project(FlexQL LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include_directories(include)

add_executable(server
    src/server/main.cpp
    src/parser/parser.cpp
    src/storage/storage.cpp
    src/storage/select.cpp
)

add_executable(flexql-client
    src/flexql_api.cpp
    src/client/main.cpp
)

add_executable(benchmark
    src/flexql_api.cpp
    src/benchmark_flexql.cpp
)

target_link_libraries(server pthread)
