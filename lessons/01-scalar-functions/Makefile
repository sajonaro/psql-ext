# PGXS supplies the compiler flags, include paths, install locations and test
# driver that match the server you are building against. Lesson 00 explains the
# mechanism, and the makefile-comment trap; this file is the same shape.

EXTENSION    = de_normkey
DATA         = sql/de_normkey--1.0.sql
MODULE_big   = de_normkey
OBJS         = src/de_normkey.o
REGRESS      = de_normkey
REGRESS_OPTS = --inputdir=test

PG_CONFIG ?= pg_config
PGXS      := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
