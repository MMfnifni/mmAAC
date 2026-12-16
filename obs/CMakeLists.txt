add_library(mmAAC_obs MODULE plugin.cpp obs33.hpp version.rc)
target_link_libraries(mmAAC_obs PRIVATE mmAAC_stream)
mmaac_compile_options(mmAAC_obs)
set_target_properties(mmAAC_obs PROPERTIES
    OUTPUT_NAME "mmaac-encoder" PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/mmaac-encoder")
install(TARGETS mmAAC_obs LIBRARY DESTINATION mmaac-encoder)
