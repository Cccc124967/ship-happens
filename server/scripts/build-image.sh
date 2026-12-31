#!/bin/sh
# 离线构建运行时镜像:用宿主机 Go 编译两个二进制,再打一个 scratch 镜像。
#
# 用在拉不动 golang 基础镜像的机器上;Dockerfile 的多阶段构建仍是标准路径。
# 需要:Go 1.23+、docker。
#
#   ./scripts/build-image.sh            # 产出 transit:local
#   IMAGE=transit:1.0 ./scripts/build-image.sh
set -eu
cd "$(dirname "$0")/.."

GO=${GO:-go}
IMAGE=${IMAGE:-transit:local}
BUILD=.build

rm -rf "$BUILD"
mkdir -p "$BUILD/bin" "$BUILD/run"

export CGO_ENABLED=0
"$GO" build -trimpath -ldflags="-s -w" -o "$BUILD/bin/transit" ./cmd/transit
"$GO" build -trimpath -ldflags="-s -w" -o "$BUILD/bin/transitctl" ./cmd/transitctl
cp config.example.toml "$BUILD/"

# scratch 里没有证书库;服务本身不发 TLS 请求,带上只是给以后留余量。
CA_COPY=
if [ -f /etc/ssl/certs/ca-certificates.crt ]; then
	cp /etc/ssl/certs/ca-certificates.crt "$BUILD/ca-certificates.crt"
	CA_COPY="COPY ca-certificates.crt /etc/ssl/certs/ca-certificates.crt"
fi

cat > "$BUILD/Dockerfile" <<EOF
FROM scratch
${CA_COPY}
COPY bin/transit /usr/local/bin/transit
COPY bin/transitctl /usr/local/bin/transitctl
COPY config.example.toml /etc/transit/config.example.toml
COPY --chown=65532:65532 run /run
USER 65532:65532
EXPOSE 8080
HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 CMD ["/usr/local/bin/transit", "healthcheck"]
ENTRYPOINT ["/usr/local/bin/transit"]
CMD ["-config", "/etc/transit/config.toml"]
EOF

docker build -f "$BUILD/Dockerfile" -t "$IMAGE" "$BUILD"
rm -rf "$BUILD"
echo "built $IMAGE"
