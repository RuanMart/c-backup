cmake_minimum_required(VERSION 3.20)

project(rinha_backend C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# -------------------------------------------------------------------
# Target CPU
#
# Mac Mini Late 2014 2.6GHz = Intel Haswell.
# Usar haswell deixa o binário reproduzível entre máquinas de build
# e ainda habilita AVX2/FMA/BMI/LZCNT compatíveis com a máquina alvo.
# -------------------------------------------------------------------

set(RINHA_RELEASE_COMPILE_FLAGS
        -O3
        -march=haswell
        -mtune=haswell
        -flto=auto
        -fomit-frame-pointer
        -fno-plt
        -fno-semantic-interposition
        -DNDEBUG
)

set(RINHA_RELEASE_LINK_FLAGS
        -flto=auto
        -Wl,-O2
        -Wl,--as-needed
)

set(RINHA_DEBUG_COMPILE_FLAGS
        -O0
        -g3
        -Wall
        -Wextra
        -Wpedantic
)

add_library(rinha_build_options INTERFACE)

target_compile_options(rinha_build_options INTERFACE
        $<$<CONFIG:Release>:${RINHA_RELEASE_COMPILE_FLAGS}>
        $<$<CONFIG:Debug>:${RINHA_DEBUG_COMPILE_FLAGS}>
)

target_compile_definitions(rinha_build_options INTERFACE
        _GNU_SOURCE
)

target_link_options(rinha_build_options INTERFACE
        $<$<CONFIG:Release>:${RINHA_RELEASE_LINK_FLAGS}>
)

# -------------------------------------------------------------------
# Backend runtime
# -------------------------------------------------------------------

add_executable(rinha_backend
        src/main.c
        src/config.c
        src/dataset.c
        src/mcc_risk.c
        src/vectorizer.c
        src/ivf_search.c
        src/http_responses.c
        src/iouring_server.c
)

target_link_libraries(rinha_backend
        PRIVATE
        rinha_build_options
        uring
        z
        m
)

# -------------------------------------------------------------------
# Offline index builder
#
# Usa as mesmas flags do runtime para manter comportamento numérico e
# otimizações consistentes. O build_index não entra na imagem final se
# o Dockerfile copiar apenas rinha_backend.
# -------------------------------------------------------------------

add_executable(build_index
        src/build_index.c
)

target_link_libraries(build_index
        PRIVATE
        rinha_build_options
        z
        m
)