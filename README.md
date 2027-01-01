# Filesystem-FFS

## Offline engineering handbook

The [Amiga FFS handbook](docs/FFS.pdf) explores **Headerless file data**. Its 46 pages include a worked image, annotated source, field tables, I/O traces, recovery exercises and a linked index.

The lab pins the provider source at [2068d0949f27](https://github.com/Infiltrator-Projects/Filesystem-FFS/tree/2068d0949f27963463f1c95c7f4ae05824ed9f61). It exercises the stated geometry. The project’s qualification limits still apply.

Save the original PDF and extract the attached `workshop.zip`. With the Linux development tools listed in the lab, run these commands from the checkout root using a fresh study directory.

```sh
mkdir study
pdfdetach -save 1 -o study/workshop.zip docs/FFS.pdf
cd study
unzip -q workshop.zip
sh run.sh
python3 construct.py empty
python3 construct.py example
cmp example.img specimen.img
```

The Python constructors use the recorded sector placements for this example. The separate compiled exercise calculates the layout through the formatter. Both work on new regular files without network access. See `START.txt` and `ORIGIN` in the attachment for prerequisites and source revisions.

## Mandatory original operating-system compatibility

**Modern implementation; original filesystem behaviour; complete native compatibility.** This is a binding engineering requirement for this provider, not a claim that qualification is already complete.

- The authoritative target is the original on-disk format and the original operating system(s) for each supported historical version and variant. Use original specifications, manuals, reference implementations and observed original-system behaviour; a modern driver or utility is an independent oracle, not a substitute for the original system.
- Media created or modified by the Common V2 provider must be recognised and usable by the original system, and original-system media must be usable by the provider. Verify bidirectional creation, reading, writing, modification, remounting and native checking/repair wherever applicable. For non-file formats, apply the equivalent native lifecycle and semantics.
- Preserve native signatures, structures, allocation rules, metadata, names, limits, feature flags, ordering, recovery semantics and variant boundaries. Implement every applicable original feature; do not invent unsupported features or silently substitute another format. Default to the original-compatible profile; later legitimate native variants must be explicitly selected where necessary.
- Better algorithms, caching, memory management, indexing, allocation and defragmentation are encouraged only when their externally observable behaviour and resulting media remain fully compatible. No private on-disk journals, reserved-field markers, proprietary extensions or modernised format semantics. Do not consume reserved space contrary to original rules.
- The production implementation remains the canonical Common V2 shared object; no kernel VFS/FUSE, external formatter or alternate production engine may substitute for it. External implementations may be used as independent test oracles only.
- Qualification must include original-system interoperability on genuine hardware or an authentic original OS running in emulation/virtualisation, including both media origins, native limits and variants, and applicable native recovery/maintenance. Record OS/version, geometry, exact source revision, operations, evidence and limitations. Modern-tool exchange, internal tests, packaging, and publication are separate evidence; none alone establishes original-system parity. Never weaken tests or report unsupported operations as successful.
- Treat any discovered incompatibility as a defect, even after a stable release. Keep implementation completion, original-system interoperability and release status distinct; explicitly record unverified scope and do not claim full compatibility before it is demonstrated.


> **Provider format boundary.** FFS owns DOS1 (standard), DOS3 (international), DOS5 (directory cache) and DOS7 (long names) as native format modes of one provider, not four independent providers. Selectors 1, 3, 5 and 7 use the same FFS provider.

Selector 1 uses standard FFS naming. Selector 3 uses international FFS naming. The same Latin-1 folding rule applies to directory hashing, lookup, insertion, removal and rename. The formatter uses 512-byte blocks on 512n and 512e devices and 4096-byte blocks on native 4Kn devices. The writer follows the detected volume geometry when a disk moves between them. DOS5 maintains directory-cache pages as each file changes. DOS7 accepts up to 106 Latin-1 characters and keeps the root count, NaC strings and overflow comment blocks consistent. The volume name remains limited to 30 characters.

## 1. Purpose and format scope

Amiga Fast File System (DOS1, DOS3, DOS5 and DOS7), distinct from OFS. Current support is restricted as described below. This repository owns the format-specific implementation of `FFS.so` for InfiltratorOS.

## 2. On-disk architecture and invariants

FFS stores raw payload blocks without the OFS 24-byte data header. The root, hashed directories, file headers, allocation bitmap and extension chains define ownership and block mapping. Native file growth allocates bitmap entries and links extension headers when the initial pointer table is exhausted.

## 3. Common V2 implementation and capabilities

Common V2 declares probe, mount, stat, enumeration, read, write, create and DOS1, DOS3, DOS5 and DOS7 format. Native file header creation, bitmap allocation and interleaved extension-chain growth are implemented. Hosted relocation for these four variants supports planning, execution, verification and replay. It recognises the 880/881 root and bitmap arrangement on supported double-density floppy images. On native 4 KiB media, replay groups all 512-byte metadata blocks by host sector, preserves neighbouring bytes and reads each updated sector back before clearing the locator. On 512e devices the driver groups transfers by physical sector. Power-loss tests exercise complete sector writes at six flush boundaries for both policies. They do not model torn sectors. The canonical entry point is `infiltrator_filesystem_api_v2`. Consumers must negotiate the actual profile and operation masks and use bounded, partition-relative host I/O. A source-level callback does not by itself establish that every format variant or host profile is qualified.

## 4. Integrity, mutation, allocation and recovery

Writes require exclusive durable host access. Do not infer DOS7 or universal directory-cache mutation, complete power-loss safety, or kernel/firmware acceptance from source tests. Keep legacy test artifacts out of production. For destructive operations, require the applicable exclusive writable host, durability contract and format-specific validation. Never silently substitute a kernel or FUSE driver or treat a rejected or unavailable operation as success. Preserve original disk-format semantics; relocation and recovery are separate from ordinary file I/O.

## 5. Build, installation and release

The target installation is `/System/Libraries/Filesystems/FFS.so` and `/System/Resources/Manuals/Filesystems/FFS.pdf`. The project release policy is a portable amd64 DEB and a CPU-native source-first RUN, with GitHub's automatic source archive; do not treat this policy statement as verification of the current installer payload. The release workflow is the authoritative executable build and package specification. Historical adapters and test artifacts are not additional production filesystem authorities.

## 6. Qualification and limitations

[Recorded qualification workflow](https://github.com/Infiltrator-Projects/Filesystem-FFS/actions/runs/45534284195) · [Current workflows](https://github.com/Infiltrator-Projects/Filesystem-FFS/actions?query=branch%3Amain). A successful workflow establishes the tested scope only, not complete original-format parity, physical-media crash safety, or production BOOT/kernel integration. Use disposable images for destructive qualification.

## 7. Technical references and provenance

- [Provider implementation](module/ffs_common.c)
- [Migration and source history](docs/DEFRAg_MIGRATION.md)
- [Earlier compact edition drawing source](docs/FFS.pdfstreams) and [PDF](docs/FFS.pdf)
- [Project philosophy](docs/PHILOSOPHY.md)
- [Common ABI](https://github.com/Infiltrator-Projects/Libraries)

The original-format reference and historical migration notes describe different evidence from the current production provider. When descriptions disagree, the current exported descriptor, implementation, executable tests and exact-revision release evidence take precedence.

The canonical specification and installed manual include the historical release chronology, DOS0-DOS7 distinctions, RDB/Kickstart boot history, validation and repair tools, TD64/NSD and large-media boundaries, directory-cache limitations, LNFS and independent source references. Historical handler support is not a claim of current provider parity.

The [engineering reference](docs/FFS-TECHNICAL-REFERENCE.md) incorporates the detailed format specification and worked exercises. The PDF and Markdown are one integrated reference; superseded editions remain in Git history.

The offline writer supports regular-file edits, directory moves and removal of empty directories. It checks the new parent chain and subtree depth, updates DOS5 cache entries and returns released DOS7 blocks to the volume count.

## Native relocation and recovery

New relocations preserve both boot blocks. The driver copies data and replacement T_LIST blocks to disjoint free space, validates the proposed directory and allocation graph, then clears the root bitmap-valid flag. One native file header switches the active chain. The driver writes and verifies the allocation map before setting the flag again. An interrupted volume requires an explicit ownership walk and bitmap reconciliation. This profile assumes durable flushes and atomic physical sector writes on aligned 512-byte, 512e and 4096-byte hosts.

The release tests interrupt all six flushes in both policies for DOS1, DOS3, DOS5 and DOS7. A separate upgrade test uses the verified 1.0.39 release to create an interrupted legacy image, corrupts a record to check refusal, then restores it for recovery. The current writer never creates a legacy locator.
