FROM fluxrm/flux-core:el8

ARG USER=fluxuser
ARG UID=1000

# Each of these names a git ref to build, or is empty to use the
# distribution's package instead.  An openpmix ref containing * names
# the newest tag that matches it.  OPENPMIX_CLIENT and OMPI install in
# the system prefix, where flux-pmix's test clients, its upmi plugin,
# and Open MPI find them as they would on any system.  OPENPMIX_SERVER
# installs under /opt/openpmix-server, and the matrix row passes
# --with-pmix-server pointing there.  Neither is built with debug,
# which would make buffers fully described.
# OPENPMIX_SERVER_CONFIGURE and OPENPMIX_CLIENT_CONFIGURE add options
# to the configure of each, e.g. --enable-legacy-clients for a 7.0
# server that must take older clients.
#
# MPICH names a release to build in place of Open MPI, against the
# client openpmix.  No distribution builds MPICH with PMIx, so there
# is no native MPICH to test.
ARG OPENPMIX_SERVER=
ARG OPENPMIX_CLIENT=
ARG OPENPMIX_SERVER_CONFIGURE=
ARG OPENPMIX_CLIENT_CONFIGURE=
ARG OMPI=
ARG MPICH=

# A built client openpmix replaces the distribution's, but the
# distribution's Open MPI depends on the distribution's pmix, so a
# client ref needs an MPI built here too (or none at all).
RUN if test -n "$OPENPMIX_CLIENT" -a -z "$OMPI$MPICH"; then \
      echo "OPENPMIX_CLIENT needs OMPI or MPICH: distribution Open MPI uses distribution pmix" >&2; \
      exit 1; \
    fi
RUN if test -n "$MPICH" -a -n "$OMPI"; then \
      echo "MPICH and OMPI cannot both be built: they share the system prefix" >&2; \
      exit 1; \
    fi

RUN \
 if test "$USER" != "fluxuser"; then  \
      sudo groupadd -g $UID $USER \
   && sudo useradd -g $USER -u $UID -d /home/$USER -m $USER \
   && sudo sh -c "printf \"$USER ALL= NOPASSWD: ALL\\n\" >> /etc/sudoers" \
   && sudo usermod -G wheel $USER \
   && sudo usermod -G wheel fluxuser ; \
 fi

# ompi can't coexist with mpich
RUN cd /tmp \
 && mkdir mvapich2 \
 && cd mvapich2 \
 && wget --tries=5 --retry-connrefused --waitretry=15 \
      http://mvapich.cse.ohio-state.edu/download/mvapich/mv2/mvapich2-2.3.6.tar.gz \
 && tar xzf mvapich2-2.3.6.tar.gz --strip-components 1 \
 && ./configure --with-device=ch3:sock --disable-fortran --prefix=/usr \
 && sudo make uninstall \
 && cd .. \
 && rm -rf mvapich2

# prereqs for building openpmix and Open MPI, plus the distribution's
# pmix when no client ref is given and its Open MPI when no Open MPI
# ref is given.  A built library and a distribution one have the same
# soname, and Open MPI's binaries carry no rpath, so only one of each
# may be installed.  The distribution's Open MPI lands under
# /usr/lib64/openmpi, which ENV puts on the paths.  There is no
# yum update: a mirror that is mid-sync can offer a package before
# the one it needs, and the update would fail the build.
RUN sudo yum -y --setopt=retries=10 --setopt=timeout=60 install \
    libevent-devel \
    zlib-devel \
    $(test -n "$OPENPMIX_CLIENT" || echo pmix-devel) \
    $(test -n "$OMPI$MPICH" || echo openmpi-devel) \
 && sudo yum -y remove mpich mpich-devel \
 && sudo yum clean all
ENV PATH=/usr/lib64/openmpi/bin:$PATH \
    PKG_CONFIG_PATH=/usr/lib64/openmpi/lib/pkgconfig:/usr/lib64/pkgconfig:/usr/share/pkgconfig

# build the client openpmix into the system prefix and the server one
# into /opt/openpmix-server, when a ref is given.  A base image may
# have left a distribution pmix's components under the prefix.
RUN retry() { for i in 1 2 3 4; do "$@" && return 0; sleep 15; done; "$@"; }; \
    for side in client server; do \
      eval ref=\$OPENPMIX_$(echo $side | tr a-z A-Z); \
      eval args=\$OPENPMIX_$(echo $side | tr a-z A-Z)_CONFIGURE; \
      test -n "$ref" || continue; \
      if test $side = client; then prefix=/usr; \
      else prefix=/opt/openpmix-server; fi; \
      sudo rm -rf $prefix/lib64/pmix $prefix/lib/pmix; \
      case $ref in *\**) tags=$(retry git ls-remote --tags --refs \
        https://github.com/openpmix/openpmix "$ref") || exit 1; \
        ref=$(echo "$tags" \
        | sed 's,.*/,,; s/rc/~rc/' | sort -V | tail -1 | sed 's/~//'); \
        echo "openpmix $side: newest tag is $ref";; esac; \
      cd /tmp \
   && retry sh -c "rm -rf openpmix; git clone -b $ref --recursive \
        --depth=1 https://github.com/openpmix/openpmix" \
   && cd openpmix \
   && ./autogen.pl \
   && ./configure --prefix=$prefix \
        --disable-sphinx $args \
   && make -j $(nproc) \
   && sudo make install \
   && cd .. \
   && rm -rf openpmix \
   || exit 1; \
    done

# build Open MPI when a ref is given
RUN retry() { for i in 1 2 3 4; do "$@" && return 0; sleep 15; done; "$@"; }; \
    if test -n "$OMPI"; then \
      cd /tmp \
   && retry sh -c "rm -rf ompi; git clone -b $OMPI --recursive \
        --depth=1 https://github.com/open-mpi/ompi" \
   && cd ompi \
   && ./autogen.pl \
   && ./configure --prefix=/usr \
        --disable-man-pages --enable-debug --enable-mem-debug \
        --with-pmix=external --with-libevent --disable-sphinx \
   && make -j $(nproc) \
   && sudo make install \
   && cd .. \
   && rm -rf ompi; \
    fi

# build MPICH when a release is given.  The release tarball needs no
# autogen, and without Fortran no python.  ch3:nemesis is the device
# that reaches every rank over tcp, as the testsuite's loopback nodes
# need; hydra is not built since Flux launches the tasks.  The pmix
# prefix is the client openpmix, built or from the distribution.
RUN if test -n "$MPICH"; then \
      cd /tmp \
   && wget --tries=5 --retry-connrefused --waitretry=15 \
        https://github.com/pmodels/mpich/releases/download/v$MPICH/mpich-$MPICH.tar.gz \
   && tar xzf mpich-$MPICH.tar.gz \
   && rm mpich-$MPICH.tar.gz \
   && cd mpich-$MPICH \
   && ./configure --prefix=/usr \
        --with-pmi=pmix --with-pmix=$(pkg-config --variable=prefix pmix) \
        --with-hwloc=/usr --with-device=ch3:nemesis --with-pm=no \
        --disable-fortran --disable-cxx --disable-romio \
        --enable-g=dbg --enable-fast=O1 \
   && make -j $(nproc) \
   && sudo make install \
   && cd .. \
   && rm -rf mpich-$MPICH; \
    fi

USER $USER
WORKDIR /home/$USER
