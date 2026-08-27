CC      = cc
CFLAGS  = -Wall -Wextra -O2 -std=gnu11
LDFLAGS =

SIM_DIR    = serv_cl/simulators
TC         = $(SIM_DIR)/test_client

PROXY_SRCS = src/proxy_main.c src/proxy_clients.c src/proxy_origin.c \
             src/proxy_cache.c src/http_parse.c
PROXY_HDRS = src/proxy.h src/http_parse.h src/proxy_cache.h

.PHONY: all simulators clean test

all: simulators proxy

simulators:
	$(MAKE) -C $(SIM_DIR)

proxy: $(PROXY_SRCS) $(PROXY_HDRS)
	$(CC) $(CFLAGS) -Isrc -o $@ $(PROXY_SRCS) $(LDFLAGS)

test: all
	bash scripts/run_tests.sh

clean:
	$(MAKE) -C $(SIM_DIR) clean
	rm -f proxy
	rm -rf cache
