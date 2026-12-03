cmake_minimum_required(VERSION 3.19)
set(TARGET geometry)
set(PUBLIC_HDR_DIR include)

# `-ffp-contract=fast` only: contraction is a local optimisation that cannot change a comparison, while
# `-ffast-math` / `/fp:fast` can -- and this library's contract depends on comparisons with NaN
# (`Size::isEmpty()` is `!(width > 0 && height > 0)`, which fast-math folds to a false result for NaN).
# The header is `constexpr`, so its out-of-line copy is folded with whichever flags the linker picks;
# with the archive's copy carrying fast-math, `Size(nan, nan).isEmpty()` answered differently depending
# on which copy won, which is what `test_geometry` caught once the objects were linked directly.
if (MSVC)
  set(OPTIMIZATION_FLAGS "")
else()
  set(OPTIMIZATION_FLAGS -ffp-contract=fast)
endif()

# ==================================================================================================
# Sources and headers
# ==================================================================================================

set(PUBLIC_HDRS
    include/coral/geometry/Arc.h
    include/coral/geometry/Color.h
    include/coral/geometry/compiler.h
    include/coral/geometry/Formula.h
    include/coral/geometry/Gradient.h
    include/coral/geometry/Matrix.h
    include/coral/geometry/MatrixDecomposition.h
    include/coral/geometry/Point.h
    include/coral/geometry/Quaternion.h
    include/coral/geometry/Rational.h
    include/coral/geometry/Rect.h
    include/coral/geometry/RoundingRadii.h
    include/coral/geometry/RoundRect.h
    include/coral/geometry/Scalar.h
    include/coral/geometry/Sigma.h
    include/coral/geometry/Size.h
    include/coral/geometry/type_traits.h
    include/coral/geometry/Vector.h
)

set(SRCS
    src/Arc.cpp
    src/Color.cpp
    src/Formula.cpp
    src/Gradient.cpp
    src/Matrix.cpp
    src/Quaternion.cpp
    src/Rational.cpp
    src/RoundingRadii.cpp
    src/RoundRect.cpp
    src/Sigma.cpp
    src/Vector.cpp
)

# ==================================================================================================
# Includes & target definition
# ==================================================================================================
include_directories(${PUBLIC_HDR_DIR})

add_library(${TARGET} OBJECT ${PUBLIC_HDRS} ${SRCS})
target_compile_options(${TARGET} PRIVATE ${OPTIMIZATION_FLAGS})
set(_coral_public_include "${PUBLIC_HDR_DIR}")
if (NOT IS_ABSOLUTE "${_coral_public_include}")
  set(_coral_public_include "${CMAKE_CURRENT_SOURCE_DIR}/${_coral_public_include}")
endif ()
target_include_directories(${TARGET} PUBLIC $<BUILD_INTERFACE:${_coral_public_include}> $<INSTALL_INTERFACE:include>)
set_target_properties(${TARGET} PROPERTIES FOLDER Libs)

# ==================================================================================================
# Dependencies
# ==================================================================================================
target_link_libraries(${TARGET} PUBLIC coral-core)

# ==================================================================================================
# Installation
# ==================================================================================================
# geometry is an object library merged into `coral-graphics`; there is no archive of its own to install.
install(DIRECTORY ${PUBLIC_HDR_DIR}/coral/${TARGET} DESTINATION include/coral)

# ==================================================================================================
# Test
# ==================================================================================================
if (CORAL_BUILD_TESTS)
# Required for the `add_test` at the end of this block to be reachable: CMake writes a directory's
# `CTestTestfile.cmake` only when `enable_testing()` has been called in that directory. See the longer note in
# CMakeLists.txt.
enable_testing()
add_executable(test_${TARGET}
    tests/test_asserts.h
    tests/test_Arc.cpp
    tests/test_Color.cpp
    tests/test_geometry.cpp
    tests/test_Matrix.cpp
    tests/test_Rational.cpp
    tests/test_Rect.cpp
    tests/test_RoundingRadii.cpp
    tests/test_RoundRect.cpp
    tests/test_saturated_math.cpp
    tests/test_Size.cpp
)
target_link_libraries(test_${TARGET} PRIVATE geometry gtest)
set_target_properties(test_${TARGET} PROPERTIES FOLDER Tests)

# Registered with CTest, which this suite was not -- see the longer note in CMakeLists.txt. Without it
# `ctest` in the build root ran fourteen tests and none of the graphics ones, while this executable was built and run by
# hand.
add_test(NAME test_${TARGET} COMMAND test_${TARGET})
set_tests_properties(test_${TARGET} PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}")
endif ()
