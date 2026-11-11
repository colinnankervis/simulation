# Simulation. Protocol headers come from the protocol repo.
# sim_event.h and libruleset5.a come from the ruleset repo.
CC := cc
CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -I../protocol -I../ruleset/include
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb)
MYSQL_LIBS := $(shell pkg-config --libs libmariadb)

.PHONY: all clean

all: build/simulation

build:
	mkdir -p build

../ruleset/build/libruleset5.a:
	$(MAKE) -C ../ruleset build/libruleset5.a

../ruleset/build/libruleset6.a:
	$(MAKE) -C ../ruleset build/libruleset6.a

build/simulation: simulation.c ../ruleset/include/sim_event.h ../ruleset/build/libruleset5.a ../ruleset/build/libruleset6.a | build
	$(CC) $(CFLAGS) $(MYSQL_CFLAGS) -o $@ simulation.c ../ruleset/build/libruleset5.a ../ruleset/build/libruleset6.a $(MYSQL_LIBS) -lpthread

clean:
	rm -rf build
