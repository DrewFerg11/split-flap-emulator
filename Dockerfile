# The emulator as an image (plan P9.2). It carries the tool and the toolchain
# but never any firmware: the entrypoint fetches the firmware commit named in
# firmware.json and builds the native executables at run time, so the image
# holds no firmware-linked build and no copy of the firmware source.
#
#   docker build -t split-flap-emulator .
#   docker run --rm -v "$PWD/out:/out" split-flap-emulator run \
#       /opt/sfemu/scenarios/three-modules.yaml \
#       --hardware /opt/sfemu/hardware/three-modules.yaml --out /out/run
#
# The base is pinned by digest; dependabot proposes updates.
ARG BASE=ubuntu:24.04@sha256:168a88cc61bdd95c8f871e3903d4e0a525e340c2b28a70dadd6d1503ecc7c391

FROM ${BASE} AS wheel
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends python3 python3-pip python3-venv \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY pyproject.toml README.md LICENSE ./
COPY src ./src
# The checkout has no tags in the build context, so the version is given.
ARG VERSION=0.0.0+container
RUN python3 -m venv /venv \
    && SETUPTOOLS_SCM_PRETEND_VERSION=${VERSION} /venv/bin/pip wheel --no-deps -w /wheels .

FROM ${BASE}
ENV DEBIAN_FRONTEND=noninteractive
# The toolchain the run-time firmware build needs: compiler, CMake, Ninja, Git
# (the firmware fetch) and Python.
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential ca-certificates cmake git ninja-build python3 python3-venv \
    && rm -rf /var/lib/apt/lists/* \
    && userdel --remove ubuntu \
    && useradd --create-home --uid 1000 sfemu
COPY --from=wheel /wheels /wheels
RUN python3 -m venv /opt/venv \
    && /opt/venv/bin/pip install --no-cache-dir --no-deps /wheels/*.whl \
    && /opt/venv/bin/pip install --no-cache-dir "PyYAML>=6.0.2,<7" \
    && rm -rf /wheels
# Sources the run-time build compiles, plus the checked-in examples.
WORKDIR /opt/sfemu
COPY CMakeLists.txt CMakePresets.json firmware.json ./
COPY core ./core
COPY shims ./shims
COPY qemu ./qemu
COPY tools ./tools
COPY scenarios ./scenarios
COPY hardware ./hardware
COPY docs ./docs
COPY LICENSE ./
COPY tools/container-entrypoint.sh /usr/local/bin/sfemu-container
RUN chmod 0755 /usr/local/bin/sfemu-container
ENV PATH=/opt/venv/bin:$PATH \
    SFEMU_HOME=/opt/sfemu \
    SFEMU_CACHE=/home/sfemu/.cache/sfemu
# Created and owned here so a volume mounted on it starts out writable.
RUN mkdir -p /home/sfemu/.cache/sfemu && chown -R sfemu:sfemu /home/sfemu/.cache
USER sfemu
WORKDIR /home/sfemu
VOLUME /home/sfemu/.cache/sfemu
ENTRYPOINT ["sfemu-container"]
CMD ["--help"]
