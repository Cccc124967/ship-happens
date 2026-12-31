# The runtime is Alpine with the ffmpeg CLI: thumbnails are rendered by
# ffmpeg (one video frame, a scaled image, or an embedded audio cover) and
# everything else is the static Go binary. The container runs as non-root; a
# root-only control socket is reachable through `docker exec -u 0`.
#
# GO_IMAGE exists so a host that cannot reach Docker Hub can still build:
#   docker build --build-arg GO_IMAGE=docker.m.daocloud.io/library/golang:1.23-alpine .
ARG GO_IMAGE=golang:1.23-alpine
FROM ${GO_IMAGE} AS build
WORKDIR /src
ENV CGO_ENABLED=0
ENV GOPROXY=https://goproxy.cn,direct
COPY go.mod go.sum ./
RUN go mod download
COPY . .
RUN go build -trimpath -ldflags="-s -w" -o /out/transit ./cmd/transit \
	&& go build -trimpath -ldflags="-s -w" -o /out/transitctl ./cmd/transitctl \
	&& mkdir -p /out/root/run

FROM alpine:3.20
RUN apk add --no-cache ffmpeg ca-certificates \
	&& mkdir -p /run \
	&& chown 65532:65532 /run \
	&& chmod 700 /run
COPY --from=build --chmod=755 /out/transit /usr/local/bin/transit
COPY --from=build --chmod=755 /out/transitctl /usr/local/bin/transitctl
COPY config.example.toml /etc/transit/config.example.toml
USER 65532:65532
EXPOSE 8080
HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
	CMD ["/usr/local/bin/transit", "healthcheck"]
ENTRYPOINT ["/usr/local/bin/transit"]
CMD ["-config", "/etc/transit/config.toml"]
