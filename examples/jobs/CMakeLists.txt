# ==================================================================================================
# CoralGraphics examples - the JobSystem demo
# ==================================================================================================
# `graphics::gpu::JobSystem` is the renderer's own CPU work-stealing pool: the same one a
# `SurfaceConfiguration` can borrow for the precompile and coverage-field stages. The demo shows the
# two forms a client actually uses -- `parallelFor` over a range, and `submit`/`Counter` for a batch --
# and checks what it observed, so running it is also a smoke test of the pool's public surface.
#
# The project is configured from examples/ (see the comment there); this file only declares targets.

add_executable(job_system_demo job_system.cpp)
target_link_libraries(job_system_demo PRIVATE coral-graphics)
set_target_properties(job_system_demo PROPERTIES
    FOLDER Tests
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
add_test(NAME job_system_demo COMMAND job_system_demo)
set_tests_properties(job_system_demo PROPERTIES TIMEOUT 120)

if (MSVC)
  target_compile_options(job_system_demo PRIVATE /utf-8 /W3)
else ()
  target_compile_options(job_system_demo PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif ()
