# Build machine entry points. The work lives in ./arctl, the builder and tests/;
# make only decides what is out of date. Themes are an input: arc ships none.
#
#   make                         players, then a profile per theme folder in $(THEMES)
#   make THEMES=~/my-themes      themes kept anywhere: each folder with a theme.toml
#   make test                    invariants and the byte-for-byte pin (test fixtures)
#   make deploy [HOST=arc]       players, units and profiles to the host
#
# THEMES defaults to ../arc-themes, a checkout next to this one.
#
# The builder records every file a profile read (theme chain, fonts, images,
# video) in $(OUT)/.<name>.d, so a profile is rebuilt only when one changes.
THEMES ?= ../arc-themes
OUT ?= build/profiles
HOST ?= arc

BIN := out/bin/arc-panel out/bin/arc-lights out/bin/arc-bake out/bin/arc-swap out/bin/arc-boot
NAMES := $(notdir $(patsubst %/theme.toml,%,$(wildcard $(THEMES)/*/theme.toml)))
PROFILES := $(NAMES:%=$(OUT)/%/manifest.json)

.PHONY: all bin profiles themes test deploy clean
all: themes bin profiles
bin: $(BIN)
profiles: themes $(PROFILES)

# stop before any work when THEMES holds no theme folder
themes:
	@[ -n "$(NAMES)" ] || { echo "make: no theme folders (DIR/theme.toml) in THEMES=$(THEMES);" \
	  "clone your themes next to arc (../arc-themes) or pass THEMES=DIR" >&2; exit 1; }

# one Docker run builds both players (no grouped targets: macOS ships make 3.81)
ifneq ($(filter-out $(wildcard $(BIN)),$(BIN)),)
.PHONY: missing-bin
out/bin/arc-panel: missing-bin
endif
out/bin/arc-panel: $(wildcard panel/*.c panel/*.h) $(wildcard lights/*.zig) lights/arc-lights.c $(wildcard tools/arc-*.c)
	./arctl bin >/dev/null
$(filter-out out/bin/arc-panel,$(BIN)): out/bin/arc-panel

out/bin/arc-compile: $(wildcard native/src/*.rs native/Cargo.* tools/linux-run)
	./arctl compiler

$(OUT)/%/manifest.json: $(THEMES)/%/theme.toml $(BIN) out/bin/arc-compile
	./arctl build $(THEMES)/$* --out $(OUT) >/dev/null

-include $(foreach n,$(NAMES),$(OUT)/.$(n).d)

test:
	tests/run.sh

deploy: all
	./arctl deploy $(HOST) $(OUT) $(NAMES)

clean:
	rm -rf out build

.PHONY: package native-test
package: bin out/bin/arc-compile
	tools/package.sh

native-test: bin out/bin/arc-compile
	cargo test --manifest-path native/Cargo.toml --locked
	tests/native.sh
