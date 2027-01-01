# Sunshine's own CMakeLists.txt loads this through CMAKE_PROJECT_Sunshine_INCLUDE, so nothing has to be changed there.
# Adds the target "bench" at the very end. The path gets written out here, because deferred calls look up variables late.
cmake_language(EVAL CODE "cmake_language(DEFER CALL include \"${CMAKE_CURRENT_LIST_DIR}/target.cmake\")")
