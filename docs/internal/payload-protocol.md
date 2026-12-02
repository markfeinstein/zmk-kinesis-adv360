# Private status payload

The authoritative layout and flags are in [adv360_split_sync.h](../../src/adv360_split_sync.h).
Version 2 has eight packed bytes: version, sequence, layer, profile, flags,
brightness, indicators and battery. Receivers require at least eight bytes,
ignore trailing bytes of the same version, and reject different versions.
Append-only same-version changes must preserve those bytes and semantics; a
structural or semantic break requires a version bump and coordinated reflashing
of both halves. Flag bit 6 is reserved and bit 7 is the bootloader command.
Event-only sync retains the last payload while the split connection is up;
periodic resend/timeout is opt-in. The channel is private to this module, not a
stable external API.
