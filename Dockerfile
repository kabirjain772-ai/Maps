FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends gcc libc6-dev libcurl4-openssl-dev ca-certificates
WORKDIR /app
COPY server.c index.html ./
RUN gcc server.c -o server -lcurl -lm -pthread
CMD ["./server"]
