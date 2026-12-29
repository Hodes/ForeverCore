option(BUILD_HODES_ANIMA "Build the HodesAnima module" 0)
option(BUILD_HODES_ANIMA_PYTHON "Embed CPython 3.12 runtime via pybind11 in HodesAnima" 0)
option(BUILD_HODES_ANIMA_GRPC "Enable gRPC soul gateway client in HodesAnima (reserved for B1)" 0)

if(NOT BUILD_HODES_ANIMA)
  return()
endif()

add_library(hodes-anima STATIC
  Movement/HodesAnimaMovement.cpp
  Runtime/AnimaPythonRuntime.cpp
  State/SoulCache.cpp
  Transport/GrpcClient.cpp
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

if(BUILD_HODES_ANIMA_GRPC)
  find_package(Threads REQUIRED)
  if(WIN32 OR MSVC)
    find_package(Protobuf CONFIG REQUIRED)
    find_package(gRPC CONFIG REQUIRED)
    set(HODES_GRPC_TARGET gRPC::grpc++ protobuf::libprotobuf)
    set(HODES_PROTOC "$<TARGET_FILE:protobuf::protoc>")
    set(HODES_GRPC_CPP_PLUGIN "$<TARGET_FILE:gRPC::grpc_cpp_plugin>")
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(HODES_GRPC REQUIRED IMPORTED_TARGET grpc++ protobuf)
    set(HODES_GRPC_TARGET PkgConfig::HODES_GRPC)
    find_program(HODES_PROTOC NAMES protoc REQUIRED)
    find_program(HODES_GRPC_CPP_PLUGIN NAMES grpc_cpp_plugin REQUIRED)
  endif()

  set(HODES_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/proto")
  set(HODES_PROTO_FILE "${HODES_PROTO_DIR}/anima.proto")
  set(HODES_PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${HODES_PROTO_GEN_DIR}")

  set(HODES_PROTO_SHA "unknown")
  if(EXISTS "${HODES_PROTO_DIR}/PROTO_SHA256")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${HODES_PROTO_DIR}/PROTO_SHA256")
    file(STRINGS "${HODES_PROTO_DIR}/PROTO_SHA256" HODES_PROTO_SHA_LINES LIMIT_COUNT 1)
    if(HODES_PROTO_SHA_LINES)
      list(GET HODES_PROTO_SHA_LINES 0 HODES_PROTO_SHA)
      string(STRIP "${HODES_PROTO_SHA}" HODES_PROTO_SHA)
    endif()
  endif()

  set(HODES_PROTO_PB_H "${HODES_PROTO_GEN_DIR}/anima.pb.h")
  set(HODES_PROTO_PB_CC "${HODES_PROTO_GEN_DIR}/anima.pb.cc")
  set(HODES_PROTO_GRPC_H "${HODES_PROTO_GEN_DIR}/anima.grpc.pb.h")
  set(HODES_PROTO_GRPC_CC "${HODES_PROTO_GEN_DIR}/anima.grpc.pb.cc")

  add_custom_command(
    OUTPUT "${HODES_PROTO_PB_H}" "${HODES_PROTO_PB_CC}" "${HODES_PROTO_GRPC_H}" "${HODES_PROTO_GRPC_CC}"
    COMMAND "${HODES_PROTOC}"
      -I "${HODES_PROTO_DIR}"
      --cpp_out="${HODES_PROTO_GEN_DIR}"
      --grpc_out="${HODES_PROTO_GEN_DIR}"
      --plugin=protoc-gen-grpc="${HODES_GRPC_CPP_PLUGIN}"
      "${HODES_PROTO_FILE}"
    DEPENDS "${HODES_PROTO_FILE}"
    COMMENT "Generating C++ Protobuf/gRPC stubs for HodesAnima (anima.proto)"
  )

  # Isolated SHARED plugin: keeps system protobuf 3.21 / gRPC++ completely separate
  # from TrinityCore's vendored protobuf 2.6.1 inside worldserver.
  add_library(hodes_anima_grpc SHARED
    Transport/GrpcPlugin.cpp
    "${HODES_PROTO_PB_CC}"
    "${HODES_PROTO_GRPC_CC}"
  )
  target_include_directories(hodes_anima_grpc
    PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}"
      "${HODES_PROTO_GEN_DIR}"
  )
  if(NOT MSVC)
    target_compile_options(hodes_anima_grpc
      PRIVATE
        -fvisibility=hidden
    )
  endif()
  set_target_properties(hodes_anima_grpc
    PROPERTIES
      CXX_STANDARD 20
      CXX_STANDARD_REQUIRED ON
  )
  target_link_libraries(hodes_anima_grpc
    PRIVATE
      ${HODES_GRPC_TARGET}
      Threads::Threads
  )
  install(TARGETS hodes_anima_grpc RUNTIME DESTINATION bin LIBRARY DESTINATION lib)

  add_dependencies(hodes-anima hodes_anima_grpc)
  if(NOT WIN32)
    target_link_libraries(hodes-anima
      PRIVATE
        ${CMAKE_DL_LIBS}
    )
  endif()
  target_compile_definitions(hodes-anima
    PRIVATE
      HODES_ANIMA_WITH_GRPC=1
      HODES_ANIMA_PROTO_SHA256="${HODES_PROTO_SHA}"
  )
  message(STATUS "HodesAnima isolated gRPC plugin enabled (libhodes_anima_grpc.so, proto sha=${HODES_PROTO_SHA})")
endif()

trinity_add_module(hodes-anima AddSC_hodes_anima)

message(STATUS "HodesAnima module enabled (Python=${BUILD_HODES_ANIMA_PYTHON}, gRPC=${BUILD_HODES_ANIMA_GRPC})")
