include(CMakeFindDependencyMacro)
find_dependency(Threads) # Little CMS locks its list of contexts
include("${CMAKE_CURRENT_LIST_DIR}/lcms2_cpp-targets.cmake")
