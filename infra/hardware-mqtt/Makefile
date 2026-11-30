# Build against the same Mosquitto/OpenSSL ABI as the target broker.
MOSQUITTO_PREFIX ?= /usr
OPENSSL_PREFIX ?= /usr
CJSON_PREFIX ?= /usr
CC ?= cc
CFLAGS += -std=c11 -Wall -Wextra -Werror -fPIC
CPPFLAGS += -I$(MOSQUITTO_PREFIX)/include -I$(OPENSSL_PREFIX)/include -I$(CJSON_PREFIX)/include
LDFLAGS += -L$(OPENSSL_PREFIX)/lib
ifeq ($(shell uname -s),Darwin)
PLUGIN = vendistri_identity.dylib
SHARED = -dynamiclib -undefined dynamic_lookup
else
PLUGIN = vendistri_identity.so
SHARED = -shared
endif

$(PLUGIN): identity_plugin.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SHARED) $< $(LDFLAGS) -lcrypto -o $@

.PHONY: clean
clean:
	rm -f vendistri_identity.so vendistri_identity.dylib
