FROM debian:bookworm-slim

RUN apt-get update \
    && apt-get install -y --no-install-recommends gcc libc6-dev curl ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

COPY server.c /app/server.c
COPY test.sh /app/test.sh

RUN gcc -O2 -Wall -Wextra -std=c11 -pthread /app/server.c -o /app/tiny_server
RUN chmod +x /app/test.sh

CMD ["/app/test.sh"]
