CXX ?= g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wpedantic
CPPFLAGS ?= -Iinclude
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
INSTALL ?= install

SOURCES := src/main.cpp src/source.cpp src/includes.cpp src/parser.cpp src/advanced.cpp src/aarch64.cpp src/compiletime.cpp src/registers.cpp src/controlflow.cpp src/tooling.cpp src/gas_macros.cpp
OBJECTS := $(patsubst src/%.cpp,build/%.o,$(SOURCES))

.PHONY: all test clean install uninstall sa-transpile vsix

all: build/scoped-asm

build/scoped-asm: $(OBJECTS)
	$(CXX) $(CXXFLAGS) $(OBJECTS) -o $@

build/%.o: src/%.cpp
	@mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

%.s: %.sa build/scoped-asm
	build/scoped-asm "$<" -o "$@" --depfile "$@.d"

sa-transpile: build/scoped-asm
	@test -n "$(SA_INPUT)" -a -n "$(SA_OUTPUT)" || { echo 'set SA_INPUT and SA_OUTPUT' >&2; exit 2; }
	build/scoped-asm "$(SA_INPUT)" -o "$(SA_OUTPUT)" --depfile "$(SA_OUTPUT).d"

install: build/scoped-asm
	$(INSTALL) -d "$(DESTDIR)$(BINDIR)"
	$(INSTALL) -m 755 build/scoped-asm "$(DESTDIR)$(BINDIR)/scoped-asm"

uninstall:
	rm -f -- "$(DESTDIR)$(BINDIR)/scoped-asm"

-include $(OBJECTS:.o=.d)
-include $(wildcard *.s.d examples/*.s.d)

test: build/scoped-asm
	python3 tests/test_headers.py build/scoped-asm
	python3 tests/test_examples.py build/scoped-asm
	python3 tests/test_physical_instructions.py build/scoped-asm
	python3 tests/test_constants_layouts.py build/scoped-asm
	python3 tests/test_register_variables.py build/scoped-asm
	python3 tests/test_control_flow.py build/scoped-asm
	python3 tests/test_allocation.py build/scoped-asm
	python3 tests/test_architectural_effects.py build/scoped-asm
	python3 tests/test_local_calls.py build/scoped-asm
	python3 tests/test_includes_braces.py build/scoped-asm
	python3 tests/test_source_expansion.py build/scoped-asm
	python3 tests/test_tooling.py build/scoped-asm
	python3 tests/test_editor_transport.py build/scoped-asm
	python3 tests/test_gas_macros_tst.py build/scoped-asm
	python3 tests/test_rev_local_labels.py build/scoped-asm
	python3 tests/test_instructions_comments.py build/scoped-asm
	python3 tests/test_bit_branches.py build/scoped-asm
	python3 tests/test_extern.py build/scoped-asm
	python3 tests/test_sections.py build/scoped-asm
	python3 tests/test_scoped_types.py build/scoped-asm
	node tests/test_editor.js
	node tests/test_editor_integration.js
	node tests/test_lifetime_view.js

vsix: build/scoped-asm editor/package.json editor/extension.js editor/core.js editor/lifetimes_markup.js editor/media/lifetimes.js editor/media/lifetimes.css editor/package_vsix.py editor/language-configuration.json editor/syntaxes/scoped-assembly.tmLanguage.json editor/snippets/scoped-assembly.code-snippets
	python3 editor/package_vsix.py dist/scoped-assembly.vsix

clean:
	rm -rf build
