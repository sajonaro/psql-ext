# PGXS supplies the compiler flags, include paths, install locations and test
# driver that match the server you are building against. Lesson 00 explains the
# mechanism, and the makefile-comment trap; this file is the same shape.

EXTENSION    = de_profile
DATA         = sql/de_profile--1.0.sql
MODULE_big   = de_profile
OBJS         = src/de_profile.o
REGRESS      = de_profile
REGRESS_OPTS = --inputdir=test

PG_CONFIG ?= pg_config
PGXS      := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
