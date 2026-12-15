# the name of the target operating system
set(CMAKE_SYSTEM_NAME Linux)

# Target architecture: i386 (default, legacy) or x86_64.
# Usage: cmake -DCMAKE_TOOLCHAIN_FILE=cmake/LinuxToolchain.cmake -DSOURCESURGE_LINUX_ARCH=x86_64 ...
if (NOT DEFINED SOURCESURGE_LINUX_ARCH)
	set(SOURCESURGE_LINUX_ARCH i386)
endif()
set(CMAKE_SYSTEM_PROCESSOR ${SOURCESURGE_LINUX_ARCH})

# which compilers to use for C and C++
set(CMAKE_C_COMPILER gcc-11)
set(CMAKE_CXX_COMPILER g++-11)

if (SOURCESURGE_LINUX_ARCH STREQUAL "x86_64")
	set(CMAKE_C_FLAGS "")
	set(CMAKE_CXX_FLAGS "-static-libgcc -static-libstdc++")
else()
	set(CMAKE_C_FLAGS -m32)
	set(CMAKE_CXX_FLAGS "-m32 -static-libgcc -static-libstdc++ -D_GLIBCXX_USE_CXX11_ABI=0")
endif()
