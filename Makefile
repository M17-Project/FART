# FART top-level helper. This Makefile runs the tasks that need Docker, such as the brand guide,
# the operator's manual, the getting started guide and the LinHT installer. Use CMake to build the C programs (see
# CMakeLists.txt).
SHELL := /bin/bash
.DEFAULT_GOAL := help
.PHONY: help latex-image brand brand-images sticker readme-figures readme-figures-check manual getting-started package package-image deploy-programs phy-tables

OUT          ?= build
LATEX_IMAGE  ?= fart-latex:trixie
BRAND_OUT    := $(OUT)/brand
MANUAL_OUT   := $(OUT)/manual
GUIDE_OUT    := $(OUT)/getting-started
README_OUT   := $(OUT)/readme
BRAND_IMAGES ?=

# FART_DOCKER_ARGS: extra arguments for docker run, for example CPU and memory limits.
DOCKER_RUN = docker run --rm $(FART_DOCKER_ARGS) -v "$(CURDIR)":/workspace -w /workspace \
	-u "$$(id -u):$$(id -g)" -e HOME=/tmp -e TEXMFVAR=/workspace/$(OUT)/texmf-var

# PHY tables of the link budget (platform/linht/field-log/link_budget.py), made by
# fart-phytest of the CMake build in build/: one PER curve per profile and the profile table.
PHYTEST      ?= build/tools/phytest/fart-phytest
PHY_TABLES   := $(OUT)/tables/phy
PHY_PROFILES := 1 2 3 4 5 6 7 8 9 10 11 12 13

# LinHT installer (platform/linht/package, docs: the operator's manual, chapter "Install on a LinHT")
PKG_IMAGE    ?= fart-linht-pkg:noble
RPI_PKG_IMAGE ?= fart-rpi-pkg:trixie
RPI_PKG_OUT  := $(OUT)/package-rpi
PKG_OUT      := $(OUT)/package
PKG_COMMIT   := $(shell git rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
PKG_DATE     := $(shell git log -1 --format=%cd --date=format:%Y%m%d 2>/dev/null || date +%Y%m%d)
PKG_DIRTY    := $(shell git diff --quiet HEAD -- 2>/dev/null || echo -dirty)
# A release is a tag vYYYY.MM.DD or vYYYY.MM.DD-N on master (CONTRIBUTING.md, the form
# is checked by scripts/release.py): at the tagged commit, or with RELEASE=TAG, the version is
# TAG-COMMIT, else DATE-COMMIT.
RELEASE      := $(or $(RELEASE),$(shell git tag --points-at HEAD 2>/dev/null | \
	grep -E '^v[0-9]{4}\.[0-9]{2}\.[0-9]{2}(-[1-9][0-9]*)?$$' | sort -V | tail -n 1))
PKG_VERSION  ?= $(or $(RELEASE),$(PKG_DATE))-$(PKG_COMMIT)$(PKG_DIRTY)
PKG_JOBS     ?= $(shell nproc)

help: ## Show this help
	@grep -hE '^[a-zA-Z0-9_-]+:.*?## ' $(MAKEFILE_LIST) | \
		awk 'BEGIN {FS = ":.*?## "}; {printf "  make %-14s %s\n", $$1, $$2}'
	@echo "  C build:            cmake -S . -B build -G Ninja && ninja -C build && ctest --test-dir build"

latex-image: ## Build the LaTeX Docker image (docker/latex.Dockerfile)
	docker build -f docker/latex.Dockerfile -t $(LATEX_IMAGE) docker

brand: ## Brand guide + logo and sticker files (LuaLaTeX in Docker) -> build/brand/
	@docker image inspect $(LATEX_IMAGE) >/dev/null 2>&1 || $(MAKE) latex-image
	$(DOCKER_RUN) $(LATEX_IMAGE) sh -c "nice -n 19 bash docs/brand/build.sh $(BRAND_OUT) $(BRAND_IMAGES)"

brand-images: ## As brand, and refresh the committed logo and sticker files in docs/images/
	$(MAKE) brand BRAND_IMAGES=docs/images

sticker: ## Sticker files only, print PDFs with cut line, SVG and PNG (LuaLaTeX in Docker) -> build/brand/
	@docker image inspect $(LATEX_IMAGE) >/dev/null 2>&1 || $(MAKE) latex-image
	$(DOCKER_RUN) $(LATEX_IMAGE) sh -c "nice -n 19 bash docs/brand/build.sh --sticker $(BRAND_OUT)"

# The drawings of README.md (docs/readme). Their PNG files are stored in docs/images/, because GitHub
# shows README images from the repository, and CI checks that they match a fresh build.
readme-figures: ## Drawings of README.md (LuaLaTeX in Docker) -> build/readme/ and docs/images/readme-*.png
	@docker image inspect $(LATEX_IMAGE) >/dev/null 2>&1 || $(MAKE) latex-image
	$(DOCKER_RUN) $(LATEX_IMAGE) sh -c "nice -n 19 bash docs/readme/build.sh $(README_OUT) docs/images"

readme-figures-check: ## Build the drawings again and compare them with docs/images/readme-*.png
	@docker image inspect $(LATEX_IMAGE) >/dev/null 2>&1 || $(MAKE) latex-image
	$(DOCKER_RUN) $(LATEX_IMAGE) sh -c "nice -n 19 bash docs/readme/build.sh $(README_OUT) && \
		MPLCONFIGDIR=$(README_OUT)/work/mpl python3 docs/readme/check-figures.py $(README_OUT) docs/images"

# The footer of the manual takes its version from PKG_VERSION (below) and its date from the commit.
MANUAL_DATE  := $(shell git log -1 --format=%cs 2>/dev/null || date +%Y-%m-%d)
manual: ## Operator's manual and man pages (LuaLaTeX in Docker) -> build/manual/
	@docker image inspect $(LATEX_IMAGE) >/dev/null 2>&1 || $(MAKE) latex-image
	$(DOCKER_RUN) $(LATEX_IMAGE) sh -c "nice -n 19 bash docs/manual-operator/build.sh $(MANUAL_OUT) \
		$(PKG_VERSION) $(MANUAL_DATE)"

# The guide names sections of the manual and draws its screens, so it is built against the manual of
# build/manual (make manual first when the manual changed since).
getting-started: ## Getting started guide (LuaLaTeX in Docker), after the manual -> build/getting-started/
	@test -f $(MANUAL_OUT)/work/fart-operator-manual.aux || $(MAKE) manual
	@docker image inspect $(LATEX_IMAGE) >/dev/null 2>&1 || $(MAKE) latex-image
	$(DOCKER_RUN) $(LATEX_IMAGE) sh -c "nice -n 19 bash docs/getting-started/build.sh $(GUIDE_OUT) \
		$(MANUAL_OUT) $(PKG_VERSION) $(MANUAL_DATE)"

phy-tables: $(PHY_TABLES)/profiles.csv $(PHY_PROFILES:%=$(PHY_TABLES)/per_p%.csv) ## PHY tables of the link budget -> build/tables/phy/ (use -j)

$(PHYTEST):
	@echo "$@ is missing: cmake -S . -B build -G Ninja && ninja -C build" >&2; exit 1

$(PHY_TABLES)/profiles.csv: $(PHYTEST)
	@mkdir -p $(@D)
	$(PHYTEST) profiles --csv > $@.tmp && mv $@.tmp $@

# AWGN, MPDU 256 bytes, 2000 frames per point, seed 1 (the default of fart-phytest)
$(PHY_TABLES)/per_p%.csv: $(PHYTEST)
	@mkdir -p $(@D)
	nice -n 19 $(PHYTEST) per --profile $* --frames 2000 --from -2 --step 0.5 --to 30 > $@.tmp && mv $@.tmp $@

package-image: ## Build the cross build image of the LinHT installer (docker/linht-pkg.Dockerfile)
	docker build -f docker/linht-pkg.Dockerfile -t $(PKG_IMAGE) docker

package: ## LinHT Rev C installer -> build/package/fart-linht-revC-VERSION-aarch64.run
	@docker image inspect $(PKG_IMAGE) >/dev/null 2>&1 || $(MAKE) package-image
	docker run --rm $(FART_DOCKER_ARGS) -v "$(CURDIR)":/workspace -w /workspace \
		-u "$$(id -u):$$(id -g)" -e HOME=/tmp -e JOBS=$(PKG_JOBS) -e M33_KMOD=$(M33_KMOD) -e M33_NPU=$(M33_NPU) \
		$(PKG_IMAGE) sh platform/linht/package/build.sh $(PKG_OUT) $(PKG_VERSION) $(PKG_COMMIT)

deploy-programs: ## fartd, fartctl, fart-linht-ctl for LinHT from DEPLOY_TREE -> build/deploy/programs (fart-deploy)
	@docker image inspect $(PKG_IMAGE) >/dev/null 2>&1 || $(MAKE) package-image
	docker run --rm $(FART_DOCKER_ARGS) -v "$(CURDIR)":/workspace -w /workspace \
		-u "$$(id -u):$$(id -g)" -e HOME=/tmp -e JOBS=$(PKG_JOBS) \
		-e PROGRAMS="fartd fartctl fart-linht-ctl" -e FART_TREE=$(DEPLOY_TREE) \
		$(PKG_IMAGE) sh platform/linht/package/build.sh $(OUT)/deploy $(PKG_VERSION) $(PKG_COMMIT)

package-rpi-image: ## Build the cross build image of the Raspberry Pi installer (docker/rpi-pkg.Dockerfile)
	docker build -f docker/rpi-pkg.Dockerfile -t $(RPI_PKG_IMAGE) docker

# HAT_SRC=DIR: the overlay from a local clone of SX1255_HAT-hw
package-rpi: ## Raspberry Pi + SX1255 HAT installer -> build/package-rpi/fart-rpi-sx1255-VERSION-aarch64.run
	@docker image inspect $(RPI_PKG_IMAGE) >/dev/null 2>&1 || $(MAKE) package-rpi-image
	docker run --rm $(FART_DOCKER_ARGS) -v "$(CURDIR)":/workspace -w /workspace \
		$(if $(HAT_SRC),-v "$(abspath $(HAT_SRC))":/hat:ro -e HAT_SRC=/hat) \
		-u "$$(id -u):$$(id -g)" -e HOME=/tmp -e JOBS=$(PKG_JOBS) \
		$(RPI_PKG_IMAGE) sh platform/rpi-sx1255/package/build.sh $(RPI_PKG_OUT) $(PKG_VERSION) $(PKG_COMMIT)
