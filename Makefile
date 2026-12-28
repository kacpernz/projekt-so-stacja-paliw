CC       = gcc
CPPFLAGS = -Iinclude -D_GNU_SOURCE
CFLAGS   = -std=gnu11 -Wall -Wextra -Werror $(OPTFLAGS)
OPTFLAGS = -O2
DEPFLAGS = -MMD -MP
LDFLAGS  =
LDLIBS   =

SRC_DIR   = src
BUILD_DIR = build

BINS = kierownik kasjer kierowca

# wildcard: moduły wspólne dochodzą w kolejnych krokach
COMMON_SRCS = $(wildcard $(addprefix $(SRC_DIR)/,common.c ipc.c logger.c))
COMMON_OBJS = $(COMMON_SRCS:$(SRC_DIR)/%.c=$(BUILD_DIR)/%.o)

DEPS = $(COMMON_OBJS:.o=.d) $(BINS:%=$(BUILD_DIR)/%.d)

DEBUG_FLAGS = -g -O0 -fsanitize=address,undefined

.PHONY: all debug clean

all: $(BINS)

$(BINS): %: $(BUILD_DIR)/%.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(LDLIBS)

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR):
	mkdir -p $@

# Pełna przebudowa, żeby nie mieszać obiektów z sanitizerami i bez nich
debug:
	$(MAKE) clean
	$(MAKE) all OPTFLAGS="$(DEBUG_FLAGS)"

clean:
	$(RM) -r $(BUILD_DIR)
	$(RM) $(BINS)

-include $(DEPS)
