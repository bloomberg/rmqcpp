cmake_minimum_required(VERSION 3.25)
project(rmq LANGUAGES C CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

option(ENABLE_COMPRESSION "Enable zstd compression support" ON)
set(RMQCPP_MAX_CONTENT_BODY_SIZE 134217728 CACHE STRING
    "Maximum content body size in bytes, from 1 to 2147483648 (2 GiB)")
set(RMQCPP_MAX_HEADER_DEPTH 32 CACHE STRING
    "Maximum nesting depth of message headers, from 3 to 128")

set(CMAKE_EXPORT_COMPILE_COMMANDS 1)

# Derive the default for enabling testing from the selected vcpkg features
set(rmqcpp_ENABLE_TESTING_DEFAULT ON)
if(VCPKG_MANIFEST_MODE AND VCPKG_MANIFEST_NO_DEFAULT_FEATURES AND NOT "tests" IN_LIST VCPKG_MANIFEST_FEATURES)
    set(rmqcpp_ENABLE_TESTING_DEFAULT OFF)
endif()
option(rmqcpp_ENABLE_TESTING "Enable testing (requires GTest)" ${rmqcpp_ENABLE_TESTING_DEFAULT})
if(rmqcpp_ENABLE_TESTING)
    enable_testing()
endif()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

add_subdirectory(src)
add_subdirectory(examples)

if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

if ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "SunPro")
    # _RWSTD_ALLOCATOR tells the solaris <memory> header to define a std::allocator
    # which conforms better to the C++ standard, which is expected by Boost. Without
    # this, the library does not build due to missing std::allocator<..>::rebind

    # "-D_XOPEN_SOURCE=500" "-D__EXTENSIONS__" tells the solaris sys/socket.h to conform
    # better to what boost asio expects (to have a msg_flags member)
    target_compile_definitions(rmq PRIVATE _RWSTD_ALLOCATOR "-D_XOPEN_SOURCE=500" "-D__EXTENSIONS__")

    # Solaris doesn't pull these symbols in automatically
    # Libraries such as bte set this manually (we don't depend on bte)
    target_link_options(rmq PUBLIC -lnsl -lsocket)

    set(PKG_LIBS "-lnsl -lsocket")
elseif("${CMAKE_CXX_COMPILER_ID}" STREQUAL "XL")
    # The ibm/xl compiler does not appreciate this boost feature
    target_compile_definitions(rmq PRIVATE BOOST_ASIO_DISABLE_HANDLER_TYPE_REQUIREMENTS)
else()
    # In general the sunpro/xl warnings are not worth the bother
    set(CMAKE_COMPILE_WARNING_AS_ERROR ON)
endif()
