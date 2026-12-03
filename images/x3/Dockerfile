# The CC-POI of the media node (TS 33.128 7.12.5/7.12.6): the eBPF program
# that copies the intercepted media off its interfaces, and the agent that
# takes the CC-TF's LI_T3 triggers and delivers the xCC over LI_X3. It runs in the media node's network namespace (a sidecar of
# rtpengine) with CAP_BPF, CAP_NET_ADMIN and CAP_SYS_ADMIN (bpffs), or
# privileged.
FROM alpine:latest AS build
RUN apk add --no-cache build-base clang llvm linux-headers libbpf-dev bpftool libxml2-dev pkgconf
WORKDIR /src
COPY . .
RUN make

FROM alpine:latest
# The BPF object is embedded in the binary: libbpf, and libxml2 for LI_T3
RUN apk add --no-cache libbpf libxml2
COPY --from=build /src/x3cap /usr/local/bin/
ENTRYPOINT ["x3cap"]
CMD ["run", "-i", "eth0", "-i", "lo", "-t", "[::]:8710"]
