# btcpuzzle lanhub client Docker image

# -------- BUILD STAGE --------
FROM nvidia/cuda:12.8.0-devel-ubuntu22.04 AS build

WORKDIR /build
RUN apt-get update && apt-get install -y \
    build-essential g++-9 libcurl4-openssl-dev libssl-dev

COPY . .
RUN make gpu=1 all


# -------- RUNTIME STAGE --------
FROM nvidia/cuda:12.8.0-runtime-ubuntu22.04

WORKDIR /app
RUN apt-get update && apt-get install -y \
    libstdc++6 libcurl4-openssl-dev libssl-dev dos2unix ca-certificates

# Hub connection (all of these are written into /app/config.toml at startup).
ENV LANHUB_URI=""
ENV WORKERNAME=""
ENV CAPABILITY="1099511627776"
ENV HEARTBEAT="30"

# Client identity.  LANHUB_NSEC is nsec1... (or 64-hex); LANHUB_HUB_NPUB pins
# the hub (leave empty to trust the first auth).
ENV LANHUB_NSEC=""
ENV LANHUB_HUB_NPUB=""

COPY --from=build /build/vanitysearch /app/btcpuzzle
COPY btcpuzzle.sh config.example.toml /app/

RUN dos2unix /app/btcpuzzle.sh && \
    chmod +x /app/btcpuzzle.sh && \
    chmod +x /app/btcpuzzle

WORKDIR /app
ENTRYPOINT ["/app/btcpuzzle.sh"]
