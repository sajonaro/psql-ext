# The server image and the build image are deliberately the SAME image.
#
# A PostgreSQL backend loads an extension by dlopen()ing a shared library out of
# its own $libdir. If we compiled in a separate container we would then have to
# ship the .so into the server's filesystem at exactly the path pg_config
# reports. Building where the server runs makes that whole class of problem
# disappear: `make install` puts the .so exactly where the backend looks.
FROM postgres:17-bookworm

# postgresql-server-dev-17 provides:
#   - the server headers (postgres.h, fmgr.h, ...)   -> $(pg_config --includedir-server)
#   - the PGXS makefile fragment                     -> $(pg_config --pgxs)
#   - the pg_regress test driver
# The official postgres image already has the PGDG apt repository configured,
# so this package resolves without adding a source list.
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential \
        postgresql-server-dev-17 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /work
