# PGXS is PostgreSQL's build system for out-of-tree extensions. It supplies the
# compiler flags, include paths, install locations and test driver that match the
# server you are building against -- you never hardcode any of them.
#
# NOTE ON COMMENTS: every assignment below is commented on its OWN line. GNU make
# keeps the whitespace between a value and a trailing `# comment`, so
# `MODULE_big = de_anatomy   # produces de_anatomy.so` would set the library name
# to "de_anatomy   " and PGXS would then try to link a file called
# "de_anatomy   .so". Inline comments are a trap in a makefile.

# Base name of the .control file.
EXTENSION    = de_anatomy

# Installed verbatim into $(pg_config --sharedir)/extension. Both full-install
# scripts and the upgrade script must be listed or CREATE EXTENSION cannot find
# them.
DATA         = sql/de_anatomy--1.0.sql \
               sql/de_anatomy--1.1.sql \
               sql/de_anatomy--1.0--1.1.sql

# MODULE_big names the shared library: this produces de_anatomy.so from OBJS.
MODULE_big   = de_anatomy
OBJS         = src/de_anatomy.o

# `make installcheck` runs test/sql/de_anatomy.sql through psql and diffs the
# result against test/expected/de_anatomy.out.
REGRESS      = de_anatomy
REGRESS_OPTS = --inputdir=test

# pg_config reports everything about the target server, including where the
# PGXS makefile fragment lives. Including it defines all the targets:
# `all`, `install`, `clean`, `installcheck`.
PG_CONFIG ?= pg_config
PGXS      := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
