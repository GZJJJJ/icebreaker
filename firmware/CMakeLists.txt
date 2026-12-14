cmake_minimum_required(VERSION 3.16)

# ESP32 is a cross-compiled target without a standalone host-style crt0.
# Let ESP-IDF perform the real firmware link instead of linking CMake's
# compiler probe as an executable.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
# The offline tool bundle's C++ frontend is unusable on this host. This
# project intentionally contains C-only application code; ESP-IDF still
# enables CXX globally, so skip its compiler probe.
set(CMAKE_CXX_COMPILER_WORKS TRUE CACHE INTERNAL "" FORCE)
set(CMAKE_CXX_COMPILER_FORCED TRUE CACHE INTERNAL "" FORCE)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(icebreaker_firmware LANGUAGES C ASM)

if(CMAKE_C_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    foreach(_dl_target __idf_espressif__esp-dl __idf_espressif__human_face_detect __idf_espressif__dl_fft)
        if(TARGET ${_dl_target})
            target_compile_options(${_dl_target} PRIVATE -Wno-unknown-warning-option -Wno-error)
        endif()
    endforeach()
    if(TARGET __idf_espressif__esp-dl)
        get_target_property(_espdl_sources __idf_espressif__esp-dl SOURCES)
        list(FILTER _espdl_sources EXCLUDE REGEX "vision/image/dl_image_bmp\\.cpp$")
        set_target_properties(__idf_espressif__esp-dl PROPERTIES SOURCES "${_espdl_sources}")
    endif()
    if(TARGET ${CMAKE_PROJECT_NAME}.elf)
        # Prebuilt libfbs_model.a was built with GCC (uint32_t = unsigned long / 'm'),
        # while esp-clang uses uint32_t = unsigned int ('j'). On ESP32-S3 ILP32 both are
        # identical 32-bit unsigned integers using the same GNU libstdc++ ABI.
        target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE
            -Wl,-u,_ZN3fbs8FbsModel13get_parameterENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEm
            -Wl,--defsym=_ZN3fbs8FbsModel13get_parameterENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEj=_ZN3fbs8FbsModel13get_parameterENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEm
            -Wl,-u,_ZN3fbs8FbsModel23get_operation_parameterENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEim
            -Wl,--defsym=_ZN3fbs8FbsModel23get_operation_parameterENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEij=_ZN3fbs8FbsModel23get_operation_parameterENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEim
            -Wl,-u,_ZN2dl4tool14malloc_alignedEjj
            -Wl,--defsym=_ZN2dl4tool14malloc_alignedEjm=_ZN2dl4tool14malloc_alignedEjj
            -Wl,-u,_ZN2dl10TensorBaseC1ESt6vectorIiSaIiEEPKvRKS3_NS_7dtype_tEbj
            -Wl,--defsym=_ZN2dl10TensorBaseC1ESt6vectorIiSaIiEEPKvRKS3_NS_7dtype_tEbm=_ZN2dl10TensorBaseC1ESt6vectorIiSaIiEEPKvRKS3_NS_7dtype_tEbj
        )
    endif()
endif()
