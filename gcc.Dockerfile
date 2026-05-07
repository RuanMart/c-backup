FROM debian:trixie-slim AS build
LABEL authors="thiagorigonatti"

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    gcc-13 \
    cmake \
    ninja-build \
    liburing-dev \
    zlib1g-dev \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src

COPY cmake/gcc.CMakeLists.txt ./CMakeLists.txt
COPY src ./src

# A máquina oficial da Rinha é Haswell. Usar haswell deixa o binário
# reproduzível entre máquinas de build e ainda habilita AVX2.
ARG C_RELEASE_FLAGS="-O3 -march=haswell -mtune=haswell -flto=auto -fomit-frame-pointer -fno-plt -fno-semantic-interposition -DNDEBUG"
ARG C_LINK_FLAGS="-flto=auto -Wl,-O2 -Wl,--as-needed -s"

RUN cmake -S . -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=gcc-13 \
    -DCMAKE_C_STANDARD=11 \
    -DCMAKE_C_STANDARD_REQUIRED=ON \
    -DCMAKE_C_EXTENSIONS=ON \
    -DCMAKE_C_FLAGS_RELEASE="${C_RELEASE_FLAGS}" \
    -DCMAKE_EXE_LINKER_FLAGS_RELEASE="${C_LINK_FLAGS}" \
    && cmake --build build --verbose -j"$(nproc)" \
    && strip /src/build/rinha_backend || true


FROM debian:trixie-slim

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    liburing2 \
    zlib1g \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

COPY --from=build /src/build/rinha_backend /app/rinha_backend
COPY resources /app/resources

# -------------------------------------------------------------------
# Arquivos carregados no startup
# -------------------------------------------------------------------
ENV INDEX_PATH=/app/resources/index.bin
ENV MCC_RISK_PATH=/app/resources/mcc_risk.json

# -------------------------------------------------------------------
# Transporte
#
# LISTEN_TCP=0 usa Unix Domain Socket. Cada instância deve sobrescrever:
#   api1 -> UDS_PATH=/sockets/api1.sock
#   api2 -> UDS_PATH=/sockets/api2.sock
# -------------------------------------------------------------------
ENV LISTEN_TCP=0
ENV UDS_PATH=/sockets/api.sock
ENV UDS_MODE=666
ENV UNLINK_UDS=1

# -------------------------------------------------------------------
# Workers
# -------------------------------------------------------------------
ENV WORKERS=1

# -------------------------------------------------------------------
# Busca IVF6 atual
#
# Config alinhada com o índice IVF6/K=2048 e runtime atual:
# - base com 8 probes;
# - retry pequeno só em fronteira 2/5 ou 3/5;
# - deep scan desligado por padrão.
# -------------------------------------------------------------------
ENV IVF_NPROBE=8
ENV IVF_RETRY_EXTRA=16
ENV RETRY_ON_BOUNDARY=1

ENV APPROVE2_EXTRA=0
ENV APPROVE2_GAP=0
ENV DENY3_EXTRA=0
ENV DENY3_GAP=0

# -------------------------------------------------------------------
# io_uring da API
# -------------------------------------------------------------------
ENV IOURING_QD=1024
ENV ACCEPT_SQES=64
ENV BACKLOG=4096
ENV IOURING_SQPOLL=0

# -------------------------------------------------------------------
# Normalização das features
# -------------------------------------------------------------------
ENV AMOUNT_DIVISOR=10000
ENV INSTALLMENTS_DIVISOR=12
ENV TX24H_DIVISOR=20
ENV KM_DIVISOR=1000
ENV MERCHANT_AMOUNT_DIVISOR=10000

ENTRYPOINT ["/app/rinha_backend"]