if (NOT UNIX)
    message(FATAL_ERROR "The ymir-gdb stdio frontend currently requires a POSIX host")
endif ()

add_executable(ymir-gdb main.cpp)
target_link_libraries(ymir-gdb PRIVATE ymir::ymir-core)
