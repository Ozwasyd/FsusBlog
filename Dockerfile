# syntax=docker/dockerfile:1
ARG NODE_VERSION=24.18.0
ARG DOTNET_SDK_VERSION=10.0.404
ARG DOTNET_ASPNET_VERSION=10.0.15

FROM node:${NODE_VERSION}-bookworm-slim AS node-tools

FROM mcr.microsoft.com/dotnet/sdk:${DOTNET_SDK_VERSION} AS builder
ARG SOURCE_COMMIT=

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates \
        g++ \
        git \
        perl \
        python3 \
    && rm -rf /var/lib/apt/lists/*

COPY --from=node-tools /usr/local/bin/node /usr/local/bin/node
COPY --from=node-tools /usr/local/lib/node_modules /usr/local/lib/node_modules
RUN ln -sfn ../lib/node_modules/npm/bin/npm-cli.js /usr/local/bin/npm \
    && ln -sfn ../lib/node_modules/npm/bin/npx-cli.js /usr/local/bin/npx \
    && ln -sfn ../lib/node_modules/corepack/dist/corepack.js /usr/local/bin/corepack \
    && node --version

WORKDIR /src
COPY . .

RUN git config --global --add safe.directory /src \
    && test -z "$(git status --porcelain)" \
    && if [ -n "${SOURCE_COMMIT}" ]; then test "$(git rev-parse HEAD)" = "${SOURCE_COMMIT}"; fi

RUN DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 \
    dotnet restore FsusBlog.V2.slnx --configfile NuGet.Config --locked-mode --source https://api.nuget.org/v3/index.json

RUN manager="$(node -p "require('./src/Web/package.json').packageManager")" \
    && npm install --global "$manager" --ignore-scripts --no-audit --no-fund \
    && pnpm --version

RUN --mount=type=secret,id=npm_token \
    set -eu; \
    test -s /run/secrets/npm_token; \
    token="$(cat /run/secrets/npm_token)"; \
    config="$(mktemp)"; \
    trap 'rm -f -- "$config"' EXIT; \
    chmod 600 "$config"; \
    printf '%s\n' "//npm.pkg.github.com/:_authToken=${token}" > "$config"; \
    NPM_CONFIG_USERCONFIG="$config" pnpm --dir src/Web fetch --ignore-scripts; \
    pnpm --dir src/Web install --offline --frozen-lockfile --ignore-scripts

RUN DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 bash tools/build-release.sh /sealed \
    && python3 -B tools/verify-release.py /sealed \
    && mkdir -p /install \
    && tar -xzf /sealed/fsusblog-v2.tar.gz -C /install \
    && (cd /install && sha256sum -c /sealed/payload.sha256) \
    && chmod -R a+rX /install \
    && chmod a+r /sealed/payload.sha256

FROM mcr.microsoft.com/dotnet/aspnet:${DOTNET_ASPNET_VERSION} AS final
ARG SOURCE_COMMIT=
ARG VERSION=

LABEL org.opencontainers.image.title="FsusBlog" \
      org.opencontainers.image.source="https://github.com/Ozwasyd/FsusBlog" \
      org.opencontainers.image.licenses="MIT" \
      org.opencontainers.image.version="${VERSION}" \
      org.opencontainers.image.revision="${SOURCE_COMMIT}"

WORKDIR /app
COPY --from=builder /install/ /app/
COPY --from=builder /sealed/payload.sha256 /app/payload.sha256

USER root
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        libfontconfig1 \
        libgssapi-krb5-2 \
    && rm -rf /var/lib/apt/lists/* \
    && install -d -m 0700 -o app -g app /var/lib/fsusblog

ENV ASPNETCORE_URLS=http://0.0.0.0:8080 \
    FSUSBLOG_DATA_DIR=/var/lib/fsusblog \
    FSUSBLOG_WEB_DIST=/app/web

EXPOSE 8080/tcp
USER 1654
ENTRYPOINT ["dotnet", "/app/server/FsusBlog.V2.Server.dll"]
