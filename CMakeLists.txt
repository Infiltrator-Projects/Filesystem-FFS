cmake_minimum_required(VERSION 3.20)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" FILESYSTEM_VERSION LIMIT_COUNT 1)
project(FilesystemFFSUnified VERSION ${FILESYSTEM_VERSION} LANGUAGES C)
include(CTest)
include(FetchContent)
find_package(OpenSSL REQUIRED)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(INFILTRATR_COMMON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(INFILTRATR_COMMON_BUILD_SHARED OFF CACHE BOOL "" FORCE)
FetchContent_Declare(infiltratr_common
    GIT_REPOSITORY https://github.com/Infiltrator-Projects/Libraries.git
    GIT_TAG 2ae380271b60df3b68f12fec36ec495ef4c0abb9)
FetchContent_MakeAvailable(infiltratr_common)
# Common is a link-time dependency; its development files must not be installed
# by this standalone filesystem package.
set_property(DIRECTORY "${infiltratr_common_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)

set(FFS "${CMAKE_CURRENT_SOURCE_DIR}/native/filesystems/ffs")
set(DEF "${CMAKE_CURRENT_SOURCE_DIR}/native/defrag")
# Production contains only Common V2 and the source-owned FFS engine.
add_library(ffs-unified SHARED
    "${FFS}/module/ffs_module.c" module/ffs_common.c
    "${FFS}/core/ffs_core.c" "${FFS}/core/ffs_primitives.c")
target_include_directories(ffs-unified PRIVATE
    "${FFS}/core" "${FFS}/module" "${DEF}"
    "${CMAKE_CURRENT_SOURCE_DIR}/compat" "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(ffs-unified PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_compile_options(ffs-unified PRIVATE
    -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden)
target_link_options(ffs-unified PRIVATE
    -Wl,-z,defs -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/module/v2-only.map)
# One standalone Common V2 ELF. Boot supplies a read-only host at run time.
target_sources(ffs-unified PRIVATE module/standalone.c)
set_source_files_properties(module/standalone.c PROPERTIES COMPILE_OPTIONS "-fno-lto")
set_target_properties(ffs-unified PROPERTIES NO_SONAME TRUE)
target_include_directories(ffs-unified PRIVATE "${infiltratr_common_SOURCE_DIR}/include")
target_compile_options(ffs-unified PRIVATE -ffunction-sections -fdata-sections -fvisibility=hidden
  -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -mno-red-zone -mgeneral-regs-only -fcf-protection=none -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
target_link_options(ffs-unified PRIVATE
  -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -mno-red-zone -mgeneral-regs-only -fcf-protection=none -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
  -nostdlib -Wl,-Bsymbolic,-z,defs,-z,noexecstack,-z,relro,-z,now,-z,nopack-relative-relocs,-z,max-page-size=4096 -Wl,--gc-sections)
add_custom_command(TARGET ffs-unified POST_BUILD
  COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/check-single-driver.sh" "$<TARGET_FILE:ffs-unified>"
  VERBATIM)
set_target_properties(ffs-unified PROPERTIES PREFIX "" OUTPUT_NAME "FFS" SUFFIX ".so")
if(BUILD_TESTING)
  add_executable(ffs-extension-media tests/ffs_extension_media.c)
  target_include_directories(ffs-extension-media PRIVATE "${infiltratr_common_SOURCE_DIR}/include")
  target_compile_options(ffs-extension-media PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(ffs-extension-media PRIVATE ${CMAKE_DL_LIBS})
  add_executable(ffs-firmware-readonly-test tests/test_ffs_firmware_readonly.c)
  target_include_directories(ffs-firmware-readonly-test PRIVATE "${infiltratr_common_SOURCE_DIR}/include")
  target_link_libraries(ffs-firmware-readonly-test PRIVATE ffs-unified)
  target_compile_options(ffs-firmware-readonly-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
  add_test(NAME ffs-firmware-readonly-lease COMMAND ffs-firmware-readonly-test)
  add_executable(ffs-common-abi-test tests/test_ffs_common.c)
    target_include_directories(ffs-common-abi-test PRIVATE
        "${FFS}/module" "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(ffs-common-abi-test PRIVATE ffs-unified InfiltratrCommon::Common)
    add_test(NAME ffs-common-abi COMMAND ffs-common-abi-test)
    add_test(NAME ffs-production-v2-only
      COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_production_v2.sh"
              "$<TARGET_FILE:ffs-unified>")
    add_executable(ffs-dropin-native-test
      tests/ffs_dropin_module_test.c
      "${FFS}/module/ffs_module.c"
      "${FFS}/core/ffs_core.c" "${FFS}/core/ffs_primitives.c")
    target_include_directories(ffs-dropin-native-test PRIVATE "${FFS}/module" "${FFS}/core")
    add_test(NAME ffs-original-native-namespace COMMAND ffs-dropin-native-test)
    add_executable(ffs-core-test tests/ffs_core_test.c
      "${FFS}/core/ffs_core.c" "${FFS}/core/ffs_primitives.c")
    target_include_directories(ffs-core-test PRIVATE "${FFS}/core")
    add_test(NAME ffs-original-core COMMAND ffs-core-test)
    add_executable(ffs-primitives-test tests/ffs_primitives_test.c
      "${FFS}/core/ffs_primitives.c")
    target_include_directories(ffs-primitives-test PRIVATE "${FFS}/core")
    add_test(NAME ffs-original-primitives COMMAND ffs-primitives-test)
endif()
install(TARGETS ffs-unified LIBRARY DESTINATION /System/Libraries/Filesystems)
# Install only this filesystem's illustrated PDF beside its native shared object.
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/docs/FFS.pdf"
        DESTINATION /System/Resources/Manuals/Filesystems RENAME "FFS.pdf")
