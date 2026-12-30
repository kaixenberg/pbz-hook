# Build environment for PBZOverlay: cross-compiles a Windows x64 DLL from Linux.
# Everything (compiler, Dear ImGui, MinHook) lives in this image; nothing is installed on the host.
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      g++-mingw-w64-x86-64-posix gcc-mingw-w64-x86-64-posix binutils-mingw-w64-x86-64 \
      git ca-certificates \
 && rm -rf /var/lib/apt/lists/*

# Pinned third-party sources.
ARG IMGUI_TAG=v1.91.8
ARG MINHOOK_TAG=v1.3.3
RUN git clone --depth 1 --branch ${IMGUI_TAG} https://github.com/ocornut/imgui.git /deps/imgui \
 && git clone --depth 1 --branch ${MINHOOK_TAG} https://github.com/TsudaKageyu/minhook.git /deps/minhook

WORKDIR /src
