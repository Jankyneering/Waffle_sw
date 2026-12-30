# Waffle WebUI container

A small, non-root Alpine/Python image that serves `tools/webserial_config.html`
and automatically updates that HTML from GitHub. It does not include PlatformIO,
the ESP-IDF toolchain, Node.js, or a web framework.

## Update behavior

- **Release** downloads `tools/webserial_config.html` from `main`.
- **Nightly** downloads it from `dev`.
- **Disabled** stops future checks but keeps the currently active HTML.
- The default is Release, with a check at startup and every **900 seconds**.
- The Update tab's **WebUI auto-update** card changes the channel and triggers an
  immediate check. The setting applies to the whole container, not just one browser.
- Settings and the active HTML persist in `/data`. A saved setting takes precedence
  over `WEBUI_CHANNEL` when a container is recreated with the same volume.
- Downloads use ETag/Last-Modified validators when available. New HTML is UTF-8
  and size/content validated, written to a temporary file, then atomically renamed.
  A failed or truncated download leaves the current WebUI active. Downloads have a
  30-second total deadline and are cancelled when the channel changes or the
  container stops.
- Validators are reused only when the repository, channel, and saved HTML hash all
  match. If a crash interrupts the HTML/status writes, the last valid HTML remains
  available as a fallback without trusting stale metadata.
- Startup checks that `/data` is writable. An existing volume with incorrect
  ownership fails loudly instead of appearing healthy with non-persistent settings.

Only the HTML auto-updates. Changes to `serve_webui.py`, the Dockerfile, or other
image contents require building and recreating the image.

## Run with Compose

From this directory:

```bash
docker compose up --build -d
```

With a Podman Compose provider, the equivalent command is:

```bash
podman compose up --build -d
```

The supplied `compose.yaml`:

- publishes only on `127.0.0.1:8000`;
- uses the persistent named volume `webui-data` at `/data`;
- runs with a read-only root filesystem, no capabilities, and no new privileges;
- sets `WEBUI_CHANNEL=release` and `WEBUI_UPDATE_INTERVAL_SECONDS=900`.

## Run directly with Docker or Podman

From the repository root:

```bash
podman build -f docker/webui/Dockerfile -t waffle-webui:dev .
podman volume create waffle-webui-data
podman run -d --name waffle-webui --restart unless-stopped \
  -p 127.0.0.1:8000:8000 \
  -v waffle-webui-data:/data \
  --read-only --cap-drop=ALL --security-opt no-new-privileges:true \
  waffle-webui:dev
```

Replace `podman` with `docker` for Docker Engine. Useful operations:

```bash
podman logs -f waffle-webui
podman ps
podman stop waffle-webui
podman rm waffle-webui
```

Removing the container does not remove the named volume or its saved channel.

### Rootless Podman UID/GID mappings

Standard Linux images contain files owned by several UIDs/GIDs. Rootless Podman
therefore needs subordinate UID/GID ranges; a single-UID mapping cannot unpack the
base image and fails with `potentially insufficient UIDs or GIDs available`.
Check the active mapping before building:

```bash
podman unshare sh -c 'cat /proc/self/uid_map; cat /proc/self/gid_map'
```

The mapping should contain a range (normally 65536 IDs), not only a single `1`-ID
entry. Local accounts can usually be configured with:

```bash
sudo usermod --add-subuids 100000-165535 --add-subgids 100000-165535 "$USER"
podman system migrate
```

Network-managed accounts (LDAP/SSSD/FreeIPA) may require equivalent entries in
`/etc/subuid` and `/etc/subgid` or centralized subid configuration instead of
`usermod`. Use a range that does not overlap other users, then run
`podman system migrate` and check the mapping again.

### Existing volumes and bind mounts

The container runs as UID/GID **10001** (`waffle`). New named volumes inherit the
image's `/data` ownership. If an existing volume or bind mount was previously
written by root, assign it to that UID/GID before starting the container. For a
rootless Podman bind mount:

```bash
podman unshare chown 10001:10001 /path/to/waffle-webui-data
```

For an existing rootful/named volume, a one-off repair container can be used:

```bash
podman run --rm -v waffle-webui-data:/data alpine chown 10001:10001 /data
```

Replace `podman` with `docker` where appropriate. The server reports the exact
path and UID in its startup error if the directory is not writable.

## Open the WebUI with WebSerial

Chromium WebSerial requires HTTPS or localhost. The pager's USB connection is
made directly by the browser; **the container does not need USB passthrough**.

For a remote server, an SSH tunnel is sufficient:

```bash
ssh -L 8000:127.0.0.1:8000 user@server
```

Then open <http://127.0.0.1:8000/webserial_config.html> on the local machine.
An existing HTTPS reverse proxy also works. Add its public hostname to
`WEBUI_ALLOWED_HOSTS`, while retaining `127.0.0.1` for the image healthcheck:

```yaml
WEBUI_ALLOWED_HOSTS: "127.0.0.1,localhost,::1,waffle.example.com"
```

Host and Origin headers are checked on every request to reduce DNS-rebinding and
cross-site settings-write risk. A proxy must preserve the public Host or set it
explicitly to one of the allowed names.

The server and its settings API are unauthenticated. Keep the default localhost
publishing, or put the container behind a trusted, authenticated HTTPS proxy.
Do not expose plain HTTP directly to an untrusted network.

## Configuration

| Variable | Default | Purpose |
|----------|---------|---------|
| `WEBUI_HOST` | `0.0.0.0` in the image | Listen address inside the container |
| `WEBUI_PORT` | `8000` | Listen port |
| `WEBUI_DATA_DIR` | `/data` | Persistent settings/status/HTML directory |
| `WEBUI_CHANNEL` | `release` | Initial channel: `release`, `nightly`, or `off` |
| `WEBUI_UPDATE_INTERVAL_SECONDS` | `900` | Delay between update checks |
| `WEBUI_REPOSITORY` | `Jankyneering/Waffle_sw` | GitHub `owner/name` used for HTML downloads |
| `WEBUI_ALLOWED_HOSTS` | `127.0.0.1,localhost,::1` | Comma-separated hostnames accepted in Host/Origin headers |

The image build context is restricted to `tools/serve_webui.py` and
`tools/webserial_config.html` by the root `.dockerignore`; local updater data,
Python bytecode, firmware sources, and other repository files are not included.

## Host development

The existing server remains backward-compatible and defaults to auto-update off:

```bash
python3 tools/serve_webui.py --port 8000
```

To try the updater without a container:

```bash
python3 tools/serve_webui.py \
  --host 127.0.0.1 --port 8000 \
  --data-dir /tmp/waffle-webui-data \
  --channel release --update-interval 900
```

When binding to a non-loopback address, also pass `--allowed-hosts` with the
server's IP/hostname and the loopback names. For example:
`--host 0.0.0.0 --allowed-hosts 127.0.0.1,localhost,10.1.1.1`. This does not add
authentication; use a trusted tunnel or HTTPS proxy.

Run the host tests from the repository root:

```bash
.venv/bin/python tests/host/run_tests.py
```
