cmake_minimum_required(VERSION 3.16)
project(nudge VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(nudge src/main.cpp)

target_link_libraries(nudge PRIVATE user32 shell32)

# Suppress the console window (optional: remove if you want console output)
# set_target_properties(nudge PROPERTIES WIN32_EXECUTABLE TRUE)
