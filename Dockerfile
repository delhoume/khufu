FROM alpine:latest as builder

RUN apk update \
  && apk upgrade \
  && apk add --no-cache \
	  git \
	  make \
	  g++ \
	  tiff-dev \
	  libjpeg-turbo-dev \
	  zlib-dev \
	  musl-dev

WORKDIR /build
COPY . /build/
RUN make clean all


# Runtime stage
FROM alpine:latest

# Install runtime dependencies
RUN apk update \
  && apk upgrade \
  && apk add --no-cache \
  libstdc++ \
  tiff \
  libjpeg-turbo

COPY --from=builder /build/khufu /app/khufu
COPY --from=builder /build/demo/ /app/
COPY --from=builder /build/openseadragon-bin-6.0.2/openseadragon.min.js /app/

RUN chmod +x /app/khufu

EXPOSE 8000
WORKDIR /app
ENTRYPOINT ["/app/khufu"]
CMD ["-d", "/app/", "-f", "/mnt/tifroot", "-p", "8000"]