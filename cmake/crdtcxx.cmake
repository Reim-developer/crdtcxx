# crdtcxx.cmake — fetch crdtcxx into a consumer project.
#
# Copy this file into your project (or include it from a checkout),
# then:
#
#   include(cmake/crdtcxx.cmake)
#   crdtcxx_default_setup()
#   target_link_libraries(my_app PRIVATE crdtcxx::crdtcxx)
#
# crdtcxx_default_setup() fetches the pinned release below and
# makes the crdtcxx::crdtcxx target available. The pin is a fixed
# tag, never resolved over the network at configure time, so a
# build is reproducible until you move the pin yourself:
#
#   crdtcxx_set_version(v0.10.0)   # before crdtcxx_default_setup()
#
# The library's own tests, examples, and benchmarks stay off in a
# consumer build. Turn one on before setup if you want it:
#
#   crdtcxx_enable_tests()
#   crdtcxx_enable_examples()
#   crdtcxx_enable_benchmarks()

# The release crdtcxx_default_setup() fetches unless overridden.
set(CRDTCXX_PINNED_VERSION "v0.10.0")

function(crdtcxx_set_version version)
    set(CRDTCXX_PINNED_VERSION "${version}" PARENT_SCOPE)
endfunction()

function(crdtcxx_enable_tests)
    set(CRDTCXX_BUILD_TESTS ON CACHE BOOL "" FORCE)
endfunction()

function(crdtcxx_enable_examples)
    set(CRDTCXX_BUILD_EXAMPLES ON CACHE BOOL "" FORCE)
endfunction()

function(crdtcxx_enable_benchmarks)
    set(CRDTCXX_BUILD_BENCHMARKS ON CACHE BOOL "" FORCE)
endfunction()

function(crdtcxx_default_setup)
    include(FetchContent)
    FetchContent_Declare(
        crdtcxx
        GIT_REPOSITORY https://github.com/Reim-developer/crdtcxx.git
        GIT_TAG ${CRDTCXX_PINNED_VERSION}
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(crdtcxx)
endfunction()
