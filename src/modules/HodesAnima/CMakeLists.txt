option(BUILD_HODES_ANIMA "Build the HodesAnima module" 0)
option(BUILD_HODES_ANIMA_PYTHON "Embed CPython 3.12 runtime via pybind11 in HodesAnima" 0)
option(BUILD_HODES_ANIMA_GRPC "Enable gRPC soul gateway client in HodesAnima (reserved for B1)" 0)

if(NOT BUILD_HODES_ANIMA)
  return()
endif()

add_library(hodes-anima STATIC
  Movement/HodesAnimaMovement.cpp
  Runtime/AnimaPythonRuntime.cpp
  HodesAnimaScripts.cpp
)

target_include_directories(hodes-anima
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(hodes-anima
  PRIVATE
    trinity-core-interface
  PUBLIC
    game-interface
)

if(BUILD_PLAYERBOT_V2)
  target_include_directories(hodes-anima
    PRIVATE
      ${CMAKE_SOURCE_DIR}/src/modules/PlayerbotV2/Api
  )
  target_compile_definitions(hodes-anima
    PRIVATE
      HODES_ANIMA_WITH_PLAYERBOT_V2=1
  )
endif()

if(BUILD_HODES_ANIMA_PYTHON)
  find_package(Python3 3.12 REQUIRED COMPONENTS Interpreter Development.Embed)
  find_package(pybind11 CONFIG REQUIRED)
  target_link_libraries(hodes-anima
    PUBLIC
      pybind11::embed
  )
  target_compile_definitions(hodes-anima
    PRIVATE
      HODES_ANIMA_WITH_PYTHON=1
  )
  message(STATUS "HodesAnima embedded Python runtime enabled (Python ${Python3_VERSION})")
endif()

trinity_add_module(hodes-anima AddSC_hodes_anima)

message(STATUS "HodesAnima module enabled (Python=${BUILD_HODES_ANIMA_PYTHON}, gRPC=${BUILD_HODES_ANIMA_GRPC})")
