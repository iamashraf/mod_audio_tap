PODMAN ?= podman
BASE_IMAGE := localhost/freeswitch-base:$(FS_VERSION:v%=%)
RUNTIME_IMAGE := localhost/mod_audio_tap:$(FS_VERSION:v%=%)
IMAGE_ARGS := --build-arg FS_VERSION=$(FS_VERSION) --build-arg LWS_COMMIT=$(LWS_COMMIT)

# This file is included before the Makefile's first rule: keep plain `make` building the module.
.DEFAULT_GOAL := mod_audio_tap.so

base:
	$(PODMAN) build $(IMAGE_ARGS) --target freeswitch -t $(BASE_IMAGE) -f Containerfile .

# Needs the module sources.
image:
	$(PODMAN) build $(IMAGE_ARGS) -t $(RUNTIME_IMAGE) -f Containerfile .

PYTHON_IMAGE := docker.io/library/python:3.14-slim-trixie@sha256:f57c4c23b985d95deea5bc5249e2f9c8a512b4cc9d5d3fd31900cbd2f5f0a604
PYTEST_ARGS ?=

receiver-test:
	$(PODMAN) run --rm --user 10001:10001 --cap-drop ALL --security-opt no-new-privileges \
		--read-only --tmpfs /tmp:exec -e HOME=/tmp -v $(CURDIR):/src:ro -w /src $(PYTHON_IMAGE) sh -c "\
		python -m venv /tmp/venv && \
		/tmp/venv/bin/pip install -q --disable-pip-version-check --no-cache-dir --require-hashes -r test/requirements.txt && \
		/tmp/venv/bin/python -B -m pytest -p no:cacheprovider -q test/test_receiver.py $(PYTEST_ARGS)"

.PHONY: base image receiver-test
