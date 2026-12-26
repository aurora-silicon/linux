==============
dm-inlinecrypt
==============

Device-Mapper's "inlinecrypt" target provides transparent encryption of block devices
using the inline encryption hardware.

For a more detailed description of inline encryption, see:
https://docs.kernel.org/block/inline-encryption.html

Parameters::

	      <cipher> <key> <iv_offset> <device path> \
	      <offset> [<#opt_params> <opt_params>]

<cipher>
    Encryption cipher type.

    The cipher specifications format is::

       cipher

    Examples::

       aes-xts-plain64

    The cipher type corresponds to the encryption modes supported by
    inline crypto in the block layer. Currently, only
    BLK_ENCRYPTION_MODE_AES_256_XTS (i.e. aes-xts-plain64) is supported.

<key>
    Supply hexadecimal key bytes or, with CONFIG_KEYS enabled, a reference
    of the form ``:<key_size>:logon:<key_description>``. The leading colon
    is required for a reference.

    For aes-xts-plain64 a raw key is 64 bytes (128 hexadecimal digits).
    The block layer accepts hardware-wrapped keys from 32 bytes through
    BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE. The device must support the
    wrapped key format and encryption configuration.

<key_size>
    Size of the keyring payload in bytes. It must match the payload length
    at table load time.

<key_description>
    Description of a logon key accessible to the caller. Include the
    service prefix and colon, and omit whitespace. Only the logon key
    type is supported.

    The target copies the payload when the table is loaded. Updating or
    revoking the key affects future lookups. An active table and a loaded
    inactive table each retain their own copy across suspend and resume.
    Reloading a table with a different key does not re-encrypt existing
    data.

    For keyring-backed tables, table status reports the reference. Two
    tables can therefore report the same reference while holding different
    key bytes. For a hexadecimal key, the target returns the key bytes
    in table status.

<iv_offset>
    The IV offset is a sector count that is added to the sector number
    before creating the IV.

<device path>
    This is the device that is going to be used as backend and contains the
    encrypted data.  You can specify it as a path like /dev/xxx or a device
    number <major>:<minor>.

<offset>
    Starting sector within the device where the encrypted data begins.

<#opt_params>
    Number of optional parameters. If there are no optional parameters,
    the optional parameters section can be skipped or #opt_params can be zero.
    Otherwise #opt_params is the number of following arguments.
    Repeated ``keytype`` or ``sector_size`` options must agree. Conflicting
    values cause the table load to fail regardless of their order.

    An example with four optional parameters::

        4 keytype:raw allow_discards sector_size:4096 iv_large_sectors

<key_type>
    Use ``keytype:raw`` (the default) or ``keytype:hw-wrapped``. This
    selects how the block layer interprets the bytes, independently of
    whether the table supplies them directly or by reference.

    The hardware takes a wrapped key only until it is reset. While a table
    with one is loaded, active or not, hibernation fails with ``EBUSY``. Once
    hibernation has begun, loading such a table fails with ``EBUSY``.

allow_discards
    Block discard requests (a.k.a. TRIM) are passed through the inlinecrypt
    device. The default is to ignore discard requests.

    WARNING: Assess the specific security risks carefully before enabling this
    option.  For example, allowing discards on encrypted devices may lead to
    the leak of information about the ciphertext device (filesystem type,
    used space etc.) if the discarded blocks can be located easily on the
    device later.

sector_size:<bytes>
    Use <bytes> as the encryption unit instead of 512 bytes sectors.
    This option can be in range 512 - 4096 bytes and must be power of two.
    Virtual device will announce this size as a minimal IO and logical sector.

iv_large_sectors
    Use <sector_size>-based sector numbers for IV generation instead of
    512-byte sectors.

    For dm-inlinecrypt, this flag must be specified when <sector_size>
    is larger than 512 bytes. The legacy 512-byte-based IV behavior is
    not supported.

    When specified, if <sector_size> is 4096 bytes, plain64 IV for the
    second sector will be 1, and <iv_offset> must be a multiple of
    <sector_size> (in 512-byte units).

Keyring example
===============

This script uses dmsetup to map the backing device given as its first
argument. It assumes a 64-byte raw key is already available as a logon
key with the description ``fde:dminlinecrypt_test_key``. The device size
must be a multiple of 4096 bytes for this example.

::

	#!/bin/sh
	sectors=$(blockdev --getsz "$1") || exit 1
	dmsetup create inlinecrypt1 --table "0 $sectors inlinecrypt aes-xts-plain64 \
	:64:logon:fde:dminlinecrypt_test_key 0 $1 0 3 keytype:raw sector_size:4096 iv_large_sectors"
