# ----------------------------
# Makefile Options
# ----------------------------

NAME = BROWSE
DESCRIPTION = "lwIP Text Web Browser"
COMPRESSED = NO
ARCHIVED = YES
# lwIP-CE owns the first 8 KiB of the default BSS window.
BSSHEAP_LOW = 0xD072C6

# Page the URL screen starts on when no URL has been saved yet.
BROWSE_HOME ?= http://info.cern.ch/
# Content buffer: a RAM AppVar (BRWSPAGE, deleted on exit) created at the
# initial size and doubled as the page grows, never past the max (AppVars
# top out at 65505 bytes). A page that needs more, or more than free user
# RAM allows, is shown truncated.
BROWSE_PAGE_INITIAL ?= 4096
BROWSE_PAGE_MAX ?= 61440

CFLAGS = -Wall -Wextra -Oz \
    -DBROWSE_HOME=\"$(BROWSE_HOME)\" \
    -DBROWSE_PAGE_INITIAL=$(BROWSE_PAGE_INITIAL)u \
    -DBROWSE_PAGE_MAX=$(BROWSE_PAGE_MAX)u
CXXFLAGS = $(CFLAGS)
LTOFLAGS = -Wall -Wextra -Oz

# ----------------------------

include $(shell cedev-config --makefile)

# Host-side tests for the parser, HTTP reader and URL code (no calculator
# needed): make host-test
.PHONY: host-test
host-test:
	cc -std=c99 -Wall -Wextra -DBROWSE_HOST_TEST -Isrc -o tests/host_test \
	    tests/host_test.c src/html.c src/http.c src/url.c
	./tests/host_test
