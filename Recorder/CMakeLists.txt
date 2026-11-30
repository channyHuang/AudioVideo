CMAKE_MINIMUM_REQUIRED(VERSION 3.8.2)

project(Recorder)

# Check C++20 support
include(CheckCXXCompilerFlag)
CHECK_CXX_COMPILER_FLAG("-std=c++20" COMPILER_SUPPORTS_CXX20)
if(COMPILER_SUPPORTS_CXX20)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++20")
  add_definitions(-DCOMPILEDWITHC20)
  message(STATUS "Using flag -std=c++20.")
else()
  message(FATAL_ERROR "The compiler ${CMAKE_CXX_COMPILER} has no C++20 support. Please use a different C++ compiler.")
endif()

find_package(OpenCV REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(OpenSSL REQUIRED)
pkg_check_modules(GST REQUIRED gstreamer-1.0 gstreamer-app-1.0)


add_subdirectory(sockpp)


FILE(GLOB FILES_C *.cpp *.c)
FILE(GLOB FILES_H *.h)

include_directories(
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/sockpp/include
  ${CMAKE_CURRENT_SOURCE_DIR}/rapidjson

  ${GST_INCLUDE_DIRS}
  ${OpenCV_INCLUDE_DIRS}
)

link_directories(${PROJECT_NAME}
)

add_executable(${PROJECT_NAME}
    ${FILES_C}
    ${FILES_H}
)

target_link_libraries(${PROJECT_NAME}
    pthread
    OpenSSL::Crypto
    sockpp

    ${GST_LIBRARIES}
    ${OpenCV_LIBS}
)
