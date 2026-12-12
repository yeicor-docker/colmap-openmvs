cmake_minimum_required(VERSION 3.20)
project(select_keyframes LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs features2d video calib3d videoio)

add_executable(select_keyframes select_keyframes.cpp)
target_link_libraries(select_keyframes PRIVATE ${OpenCV_LIBS})
target_compile_options(select_keyframes PRIVATE -Wall -Wextra)

install(TARGETS select_keyframes RUNTIME DESTINATION bin)
