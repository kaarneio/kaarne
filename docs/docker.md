# Running kaarne in Docker (experimental)

Docker support is experimental for local builds. No Docker image is published as part of this release.

The commands marked "checked" below were run, with other image,
container and volume names, against an image built from this repository's `Dockerfile`; the ones marked "not tested"
were not, and are given as the compose form of a checked command. `docker compose run` and `docker compose up` have
not been executed; the checked plain `docker run` commands use the same image and the same entrypoint
(`/usr/local/bin/kaarned`) as the compose service.

The image holds three programs (`/usr/local/bin/kaarned`, `/usr/local/bin/kaarne-index`, `/usr/local/bin/kaarne-agent-host`,
all built by the `kaarne-programs` target) and the dashboard
(`/usr/local/share/kaarne/web`). The data lives in the volume mounted at `/var/lib/kaarne`, owned by the unprivileged
user `kaarne`. The server listens on `0.0.0.0:8779` inside the container.

## 1. Build the image

Checked:

```sh
docker build -t kaarne:local .
```

The first build downloads the dependencies (tree-sitter and its grammars, SQLite, nlohmann::json, cpp-httplib), so it
needs network access; later builds reuse a BuildKit cache.

Not tested: `docker compose build` (it builds the same `Dockerfile` and tags the image `kaarne:local`).

## 2. Create the first administrator (once, before the first start)

The server refuses to listen on a non-loopback address while no principal exists, so a container started on an empty
volume exits at once with:

```
Kaarne: refusing to bind "0.0.0.0" (not loopback) — no active principal exists yet. Run `kaarne --add-principal <slug> --admin` first.
```

Create the first administrator with a short, one-off container on the same volume. Arguments after the image name go
to the server binary.

Checked:

```sh
docker run --rm -v kaarne-data:/var/lib/kaarne kaarne:local --add-principal <slug> --admin
```

It prints a bearer token **once**. Copy it yourself from the terminal into wherever you keep secrets. Do not put it in
`docker-compose.yml`, an `.env` file or any other file in the project, and do not create the administrator from a
long-lived container whose log would keep the token: `--rm` removes this container, and its log with it, when it
exits.

Not tested, the compose form of the same step (it uses the compose volume `kaarne_kaarne-data`):

```sh
docker compose run --rm kaarned --add-principal <slug> --admin
```

## 3. Start the server

Checked:

```sh
docker run -d --name kaarne -p 8779:8779 -v kaarne-data:/var/lib/kaarne kaarne:local
```

Not tested: `docker compose up -d`. The compose project is named `kaarne`, so its volume is always
`kaarne_kaarne-data`, whatever the folder is called. The host port is `KAARNE_HOST_PORT` (default `8779`), for
example `KAARNE_HOST_PORT=18779 docker compose up -d` when 8779 is already taken on the host.

## 4. Check it

Checked, with the host port you published:

```sh
curl -i http://127.0.0.1:8779/healthz
curl -i http://127.0.0.1:8779/
```

Both answer `HTTP/1.1 200 OK`; the second returns the dashboard's `index.html`. The API needs the token:
`curl -i http://127.0.0.1:8779/api/status` without one answers `HTTP/1.1 401 Unauthorized`.

The server writes which dashboard folder it serves into its own log inside the volume. Checked:

```sh
docker exec kaarne sh -c 'grep -rh "web root" /var/lib/kaarne/.kaarne/logs'
```

The line must end in `(source=env KAARNE_WEB_ROOT)`:

```
[<timestamp> pid=1 tid=1] web root: /usr/local/share/kaarne/web (source=env KAARNE_WEB_ROOT)
```

Any other source means the dashboard is not the one in the image.

## Notes

- TLS is not built in. Put a reverse proxy in front of the container for it; see the comment in `docker-compose.yml`.
- Keep the volume on local storage, never a network share: the database is SQLite.
