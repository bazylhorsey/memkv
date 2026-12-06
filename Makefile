MODULE_big = memkv
OBJS = memkv.o kvhash.o strings.o hashes.o ratelimit.o worker.o tx.o fetch.o zset.o list.o
EXTENSION = memkv
DATA = memkv--0.2.0.sql
PGFILEDESC = "memkv - key-value store in shared memory"

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
