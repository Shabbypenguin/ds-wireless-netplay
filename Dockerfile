# fsr-relay in a container: a fully static build (musl) in an empty image.
#   docker build -t fsr-relay .
#   docker run -d --name fsr-relay -p 27400:27400/udp fsr-relay
FROM alpine:3.21 AS build
RUN apk add --no-cache g++
WORKDIR /src
COPY src/netplay/protocol.hpp src/netplay/
COPY src/relay/relay_main.cpp src/relay/
RUN g++ -std=c++20 -O2 -static -s -Isrc/netplay src/relay/relay_main.cpp -o /fsr-relay

FROM scratch
COPY --from=build /fsr-relay /fsr-relay
USER 65534:65534
EXPOSE 27400/udp
ENTRYPOINT ["/fsr-relay"]
CMD ["--port", "27400"]
