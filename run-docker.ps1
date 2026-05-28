param(
    [int]$HostPort = 8081,
    [string]$Image = "tiny-c-server-test"
)

docker run --rm -p "${HostPort}:8080" --entrypoint /app/tiny_server $Image
