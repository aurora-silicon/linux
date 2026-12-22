.. SPDX-License-Identifier: GPL-2.0

==============================
The Aurora distribution kernel
==============================

Fedora, Arch (and Omarchy), Debian, Ubuntu and NixOS ship the same kernel for
Apple silicon Macs. It is compiled once per commit, and each distribution
packages the result.

Configuration
=============

The configuration is ``make aurora_dist_defconfig asahi.config
aurora-dist.config``, all in ``arch/arm64/configs/``:

``aurora_dist_defconfig``
  The base: file systems, networking and peripheral drivers. Regenerate it with
  ``make savedefconfig`` after merging the two fragments.

``asahi.config``
  Apple silicon hardware. Every configuration for these Macs uses it.

``aurora-dist.config``
  Policy for all distributions, with the reason for each choice.

There is no fragment for a single distribution. A difference belongs in the
distribution's boot arguments or packaging:

=========================  ====================================================
Difference                 Where it is handled
=========================  ====================================================
SELinux or AppArmor        Both are built in and only one can be active.
                           SELinux is first in ``CONFIG_LSM``, so Fedora needs
                           no argument. Arch, Debian and Ubuntu boot with
                           ``security=apparmor``. NixOS sets its own ``lsm=``.
Measured boot              IMA and the TPM driver are always built in. The
                           policy applies only on an EFI secure boot.
Module compression         Modules are not compressed. A package may not
                           compress, strip or sign them again, because that
                           breaks their signature.
Release name               The same for everybody, see below.
File locations             Packages copy the image, device trees and headers to
                           the places their boot tools use.
=========================  ====================================================

Release name
============

``uname -r`` is ``<version>-aurora<N>``, for example ``7.3.0-aurora1``. ``N``
counts the published builds of that kernel version, on ``main`` and the
``release/`` branches together, and starts at 1 again for the next version. The
name is compiled into the image and into every module, so it is the same
everywhere and cannot contain a distribution's package revision.
``source.commit`` in the archive names the commit. ``N`` is 0 in pull request
builds, which are not published.

To withdraw a change, revert it on ``main`` and build that commit. Pinning an
older build instead gives a name that sorts below the kernel it replaces.

Building and pinning
====================

::

   gh workflow run kernel-dist.yml -R aurora-silicon/linux -f commit=<sha>

The commit is on ``main`` or on a ``release/`` branch. The workflow builds it on
arm64, boots the result under QEMU, loads every module and publishes
``kernel-dist-<release>.tar.xz`` in the prerelease ``dist-<release>``, with a
build provenance attestation. Its summary shows the URL and SHA-256 to pin. A
commit is published only once.

A build from a ``release/`` branch has the prerelease ``dist-release-<release>``
instead, so that the trackers, which take the newest ``dist-<release>``, stay on
``main``. Pin it by hand. A branch without ``.github/kernel-dist`` is built with
the script and configuration on ``main``.

The ``kernel-dist-repackage`` workflow builds the package of every distribution
from one archive and keeps them as artifacts of the run. That shows that the
packaging accepts a kernel before it is pinned. Every ``kernel-dist`` run calls it
with its own archive. Started by hand it takes a published kernel, by default the
newest.
The packages are not signed: each distribution builds, signs and publishes its
own in its own repository.

Contents of the archive, below ``kernel-dist-<release>/``:

===========================  ==================================================
``Image``                    The kernel, with an EFI stub
``lib/modules/<release>/``   Signed modules with their index files. ``apfs`` is
                             in ``extra/``.
``dtb/apple/``               Device trees
``headers/``                 Build tree for external modules
``vdso/``                    Unstripped vDSO files
``config``, ``System.map``
``aurora-userpages/``        Source of the ``userpages`` program, which each
                             distribution compiles against its own C library
``module-signing-cert.der``  Certificate of the key that signed the modules
``kernel.release``, ``source.commit``, ``apfs.commit``, ``toolchain``
===========================  ==================================================

Modules are signed with a key that exists only during the build. Modules built
later, for example by DKMS, need a key of their own, as before.

The compiler is LLVM 22 although some distributions have LLVM 23. The
configuration records compiler flags that external modules then use, and clang
22 rejects one that clang 23 records. Headers from a clang 22 build work with
both.
