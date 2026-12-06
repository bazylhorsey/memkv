# syntax=docker/dockerfile:1.7
#   docker build -t memkv .                              # PostgreSQL 19
#   docker build --build-arg PG_MAJOR=17 -t memkv:pg17 .  # or 17, or 18
#   docker run -d --name memkv --shm-size=256m -e POSTGRES_PASSWORD=postgres \
#              -p 5432:5432 memkv
#   psql -h localhost -U postgres -c "CREATE EXTENSION memkv" \
#        -c "SELECT memkv.set('hello', 'world'), memkv.get('hello')"
#
# memkv runs on PostgreSQL 17, 18 and 19, on the official images, with no
# shared_preload_libraries and no restart.
ARG PG_MAJOR=19

FROM postgres:${PG_MAJOR} AS build
ARG PG_MAJOR
RUN apt-get update \
 && apt-get install -y --no-install-recommends build-essential postgresql-server-dev-${PG_MAJOR} \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY Makefile memkv.control memkv--*.sql *.c *.h ./
RUN make PG_CONFIG=/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config \
 && make PG_CONFIG=/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config install DESTDIR=/out

FROM postgres:${PG_MAJOR}
ARG PG_MAJOR
LABEL org.opencontainers.image.source="https://github.com/bazylhorsey/memkv" \
      org.opencontainers.image.description="PostgreSQL ${PG_MAJOR} with memkv: a key-value store in shared memory that commits with your transaction, no preload needed" \
      org.opencontainers.image.licenses="PostgreSQL"
COPY --from=build /out/ /
# memkv keeps its data in dynamic shared memory, which lives in /dev/shm.
# Docker gives a container 64 MB of it by default, so run with --shm-size
# larger than memkv.max_memory (64MB unless you change it).
