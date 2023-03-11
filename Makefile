# Builds the compiler (build/pyaot) and the runtime every program is linked
# with (build/runtime.o).
#
# Needs LLVM 15: tools/setup_llvm.sh puts it in toolchain/, where this file
# looks first; another installation can be used with
#     make LLVM_CONFIG=/path/to/llvm-config
# Bison 3 and Flex 2.6 come from Homebrew on macOS (the Bison macOS ships is
# too old) and from PATH elsewhere.

ifneq ($(shell command -v brew 2>/dev/null),)
BISON ?= $(shell brew --prefix bison)/bin/bison
FLEX  ?= $(shell brew --prefix flex)/bin/flex
else
BISON ?= bison
FLEX  ?= flex
endif

ifeq ($(origin CXX),default)
CXX := clang++
endif
PYTHON ?= python3
BUILD  := build

LLVM_CONFIG ?= $(wildcard toolchain/llvm/bin/llvm-config)
ifneq ($(filter-out clean,$(or $(MAKECMDGOALS),all)),)
ifeq ($(LLVM_CONFIG),)
$(error LLVM not found: run sh tools/setup_llvm.sh, or pass LLVM_CONFIG=/path/to/llvm-config)
endif
ifneq ($(firstword $(subst ., ,$(shell $(LLVM_CONFIG) --version))),15)
$(error $(LLVM_CONFIG) is not LLVM 15)
endif
endif

# Without LLVM (make clean) llvm-config is not run at all.
llvm_config = $(if $(LLVM_CONFIG),$(shell $(LLVM_CONFIG) $(1) 2>/dev/null))

# LLVM's headers are included as system headers, so that warnings are only
# reported for our own code. llvm-config's -std=c++14 is replaced by C++17.
LLVM_CXXFLAGS := $(patsubst -I%,-isystem %,$(filter-out -std=%,$(call llvm_config,--cxxflags)))
LLVM_LDFLAGS  := $(call llvm_config,--ldflags)
LLVM_LIBS     := $(call llvm_config,--libs core native passes) $(call llvm_config,--system-libs)

CXXFLAGS ?= -O2
CFLAGS   ?= -O2
ALL_CXXFLAGS = $(CXXFLAGS) $(LLVM_CXXFLAGS) -std=c++17 -Wall -Wextra -Isrc -I$(BUILD) -MMD -MP

OBJS := $(BUILD)/main.o $(BUILD)/sema.o $(BUILD)/codegen.o $(BUILD)/parser.tab.o $(BUILD)/lex.yy.o

.PHONY: all test bench clean

all: $(BUILD)/pyaot $(BUILD)/runtime.o

$(BUILD)/pyaot: $(OBJS)
	$(CXX) $(LDFLAGS) $(OBJS) $(LLVM_LDFLAGS) $(LLVM_LIBS) -o $@

$(BUILD)/runtime.o: src/runtime.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -c $< -o $@

# One bison run writes both the parser and its header.
$(BUILD)/%.tab.cpp $(BUILD)/%.tab.hpp: src/%.y
	@mkdir -p $(BUILD)
	$(BISON) -Wall -d -o $(BUILD)/$*.tab.cpp $<

$(BUILD)/lex.yy.cpp: src/lexer.l $(BUILD)/parser.tab.hpp
	$(FLEX) -o $@ $<

$(BUILD)/%.o: src/%.cpp $(BUILD)/parser.tab.hpp
	$(CXX) $(ALL_CXXFLAGS) -c $< -o $@

# Warnings in generated code are not ours to fix.
$(BUILD)/%.tab.o: $(BUILD)/%.tab.cpp
	$(CXX) $(ALL_CXXFLAGS) -Wno-unused-function -c $< -o $@

$(BUILD)/lex.yy.o: $(BUILD)/lex.yy.cpp
	$(CXX) $(ALL_CXXFLAGS) -Wno-unused-function -Wno-sign-compare -Wno-unused-parameter -c $< -o $@

test: all
	$(PYTHON) tests/run_tests.py

bench: all
	$(PYTHON) bench/bench.py

clean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d)
