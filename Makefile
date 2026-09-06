CC      = cc
CFLAGS  = -Wall -Wextra -O2 -std=gnu11
LDFLAGS =

SIM_DIR = serv_cl/simulators
TC      = $(SIM_DIR)/test_client
PORT    = 8080

PROXY_SRCS = src/proxy_main.c src/proxy_clients.c src/proxy_origin.c \
             src/proxy_cache.c src/http_parse.c
PROXY_HDRS = src/proxy.h src/http_parse.h src/proxy_cache.h

# make             build proxy and simulators
# make test        end-to-end checks (core, 503, 413, origin failure, shutdown)
# make test-cache  cache hit and FIFO eviction
# make stop        stop a running proxy and its origin
# make clean       remove binaries, log and cache

.PHONY: all simulators test test-cache stop clean

all: simulators proxy

simulators:
	$(MAKE) -C $(SIM_DIR)

proxy: $(PROXY_SRCS) $(PROXY_HDRS)
	$(CC) $(CFLAGS) -Isrc -o $@ $(PROXY_SRCS) $(LDFLAGS)

test: all
	-pkill -x proxy
	-pkill -x origin_pipes
	sleep 0.3
	rm -f proxy.log
	./proxy > proxy.log 2>&1 &
	sleep 0.5
	$(TC) 127.0.0.1 $(PORT) scenario all
	sleep 0.5
	$(TC) 127.0.0.1 $(PORT) eleven
	$(TC) 127.0.0.1 $(PORT) oversized-header
	$(TC) 127.0.0.1 $(PORT) concurrent 10
	$(TC) 127.0.0.1 $(PORT) big | grep -q "200 OK"
	$(TC) 127.0.0.1 $(PORT) raw serv_cl/samples/post_forbidden.http | grep -q "403 Forbidden"
	pkill -x origin_pipes
	sleep 0.5
	$(TC) 127.0.0.1 $(PORT) get /user | grep -q "502 Bad Gateway"
	pkill -INT -x proxy
	sleep 0.5
	grep -q "proxy stopped" proxy.log
	! pgrep -x origin_pipes

test-cache: all
	-pkill -x proxy
	-pkill -x origin_pipes
	sleep 0.3
	rm -f proxy.log
	./proxy > proxy.log 2>&1 &
	sleep 0.5
	$(TC) 127.0.0.1 $(PORT) get /index > /dev/null
	$(TC) 127.0.0.1 $(PORT) get /data > /dev/null
	$(TC) 127.0.0.1 $(PORT) get /user > /dev/null
	$(TC) 127.0.0.1 $(PORT) get /big > /dev/null
	$(TC) 127.0.0.1 $(PORT) get /empty > /dev/null
	$(TC) 127.0.0.1 $(PORT) get / > /dev/null
	$(TC) 127.0.0.1 $(PORT) head /index > /dev/null
	$(TC) 127.0.0.1 $(PORT) head /data > /dev/null
	$(TC) 127.0.0.1 $(PORT) head /user > /dev/null
	$(TC) 127.0.0.1 $(PORT) head /big > /dev/null
	$(TC) 127.0.0.1 $(PORT) head /empty > /dev/null
	$(TC) 127.0.0.1 $(PORT) head / > /dev/null
	grep -q "FIFO evicted" proxy.log
	$(TC) 127.0.0.1 $(PORT) get /index > /dev/null
	$(TC) 127.0.0.1 $(PORT) get /index > /dev/null
	grep -q "cache HIT: GET /index" proxy.log
	pkill -INT -x proxy

stop:
	-pkill -INT -x proxy
	-pkill -x origin_pipes

clean:
	$(MAKE) -C $(SIM_DIR) clean
	rm -f proxy proxy.log
	rm -rf cache
