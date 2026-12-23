FROM ubuntu:26.04 AS amqpprox_build_environment

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    cmake \
    curl \
    g++ \
    git \
    make \
    ninja-build \
    perl \
    pkg-config \
    socat \
    tar \
    unzip \
    zip \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /source

RUN git clone https://github.com/bloomberg/amqpprox.git /source

ENV BUILDDIR=/source/build
ENV VCPKG_ROOT=/source/build/vcpkg
ENV VCPKG_FORCE_SYSTEM_BINARIES=1

RUN make setup && make init && make

EXPOSE 5700 5672 5671

ENV AMQPPROX_DIR=/source/build
COPY start_proxy.sh /source/start_proxy.sh

CMD /source/start_proxy.sh
