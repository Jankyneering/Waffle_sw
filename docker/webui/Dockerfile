# syntax=docker/dockerfile:1
FROM python:3.14-alpine

LABEL org.opencontainers.image.title="Waffle WebUI" \
      org.opencontainers.image.source="https://github.com/Jankyneering/Waffle_sw"

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    WEBUI_HOST=0.0.0.0 \
    WEBUI_PORT=8000 \
    WEBUI_DATA_DIR=/data \
    WEBUI_CHANNEL=release \
    WEBUI_UPDATE_INTERVAL_SECONDS=900 \
    WEBUI_REPOSITORY=Jankyneering/Waffle_sw \
    WEBUI_ALLOWED_HOSTS=127.0.0.1,localhost,::1

RUN apk add --no-cache ca-certificates \
    && addgroup -S -g 10001 waffle \
    && adduser -S -D -H -u 10001 -G waffle waffle \
    && mkdir -p /data \
    && chown waffle:waffle /data

WORKDIR /app
COPY --chown=waffle:waffle tools/serve_webui.py tools/webserial_config.html ./

USER waffle
VOLUME ["/data"]
EXPOSE 8000

HEALTHCHECK --interval=30s --timeout=5s --start-period=15s --retries=3 \
  CMD python -c "import json,urllib.request; s=json.load(urllib.request.urlopen('http://127.0.0.1:8000/api/webui/status', timeout=3)); assert s['persistent'] or not s['autoUpdate'], 'persistent data directory is not writable'"

ENTRYPOINT ["python", "/app/serve_webui.py"]
