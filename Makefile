# Simulation. Protocol headers come from the protocol repo.
# sim_event.h and libruleset6.a come from the ruleset repo.
CC := cc
CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -I../protocol -I../ruleset/include
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb)
MYSQL_LIBS := $(shell pkg-config --libs libmariadb)

.PHONY: all test clean

all: build/simulation

test: build/scaffold_test
	./build/scaffold_test

build:
	mkdir -p build

../ruleset/build/libruleset6.a:
	$(MAKE) -C ../ruleset build/libruleset6.a

build/simulation: simulation.c scaffold.c world_step.c scaffold.h world_step.h ../ruleset/include/sim_event.h ../ruleset/build/libruleset6.a | build
	$(CC) $(CFLAGS) $(MYSQL_CFLAGS) -o $@ simulation.c scaffold.c world_step.c ../ruleset/build/libruleset6.a $(MYSQL_LIBS) -lpthread

build/scaffold_test: scaffold_test.c scaffold.c world_step.c scaffold.h world_step.h ../ruleset/build/libruleset6.a | build
	$(CC) $(CFLAGS) -o $@ scaffold_test.c scaffold.c world_step.c ../ruleset/build/libruleset6.a -lpthread

clean:
	rm -rf build
