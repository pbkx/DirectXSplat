# A compiler DLL on the system can hide an unintended dependency at startup.
execute_process(
  COMMAND "${DIRECTXSPLAT_LINKER}" /dump /nologo /dependents "${DIRECTXSPLAT_EXECUTABLE}"
  OUTPUT_VARIABLE imports
  COMMAND_ERROR_IS_FATAL ANY
)
string(TOLOWER "${imports}" imports)
if(NOT imports MATCHES "\n[ \t]+[^\r\n]+[.]dll")
  message(FATAL_ERROR "Could not read DLL imports from ${DIRECTXSPLAT_EXECUTABLE}")
endif()
if(imports MATCHES "\n[ \t]+((dxcompiler|dxil|d3dcompiler(_[0-9]+)?)[.]dll)[\r\n]")
  message(FATAL_ERROR "${DIRECTXSPLAT_EXECUTABLE} imports ${CMAKE_MATCH_1}")
endif()
