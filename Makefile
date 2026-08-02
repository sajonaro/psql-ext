# Host-side entry point.
#
# Nothing here runs a compiler, a database or psql on your machine -- every
# recipe hands the real work to the container. All you need installed is
# docker, docker compose, and make.

COMPOSE ?= docker compose
PG      := $(COMPOSE) exec -T pg

# psql and pg_regress connect over the local socket as the postgres superuser.
PGENV   := env PGUSER=postgres PGHOST=/var/run/postgresql PGDATABASE=lessons

# Lesson directory names, discovered from the filesystem: adding a lesson
# directory is all it takes for `make test` to pick it up.
LESSONS := $(sort $(notdir $(wildcard lessons/*)))

.PHONY: up down lesson test psql shell

# Start PostgreSQL 17, building the image the first time. Blocks until the
# server is actually accepting connections, not merely started.
up:
	$(COMPOSE) up -d --build --wait pg

# Stop the container. The data volume survives; `docker compose down -v` also
# removes it, which is how you start completely over.
down:
	$(COMPOSE) down

# Build, install and test ONE lesson:  make lesson N=03
lesson: up
	@test -n "$(N)" || { echo "usage: make lesson N=03"; exit 1; }
	@dir=$$(ls -d lessons/$(N)-* 2>/dev/null | head -1); \
	test -n "$$dir" || { echo "no lesson matching '$(N)'"; exit 1; }; \
	$(PG) make -C /work/$$dir install && \
	$(PG) $(PGENV) make -C /work/$$dir installcheck

# Build, install and test every lesson.
test: up
	@fail=0; \
	for l in $(LESSONS); do \
		echo "==> $$l"; \
		$(PG) make -C /work/lessons/$$l install || exit 1; \
		$(PG) $(PGENV) make -C /work/lessons/$$l installcheck || fail=1; \
	done; \
	if [ $$fail -ne 0 ]; then \
		echo "TESTS FAILED -- see lessons/*/regression.diffs"; exit 1; \
	fi; \
	echo "ALL LESSONS PASS"

# Interactive psql session on the `lessons` database.
psql: up
	$(COMPOSE) exec pg $(PGENV) psql

# Interactive shell inside the container, at /work.
shell: up
	$(COMPOSE) exec pg bash
