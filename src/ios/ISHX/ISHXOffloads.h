//
//  ISHXOffloads.h
//  iSHX
//
//  The shell commands iSHX adds to Open Minis's native offloads:
//
//    minis-bonjour   Bonjour for the shell (src/shared/cli/bonjour.md),
//                    which siboot uses to pair this iPhone with itself.
//    *.wasm          rootshell-compatible WASM programs: `./siboot-pair.wasm`
//                    runs as it does in rootshell's local shell.
//    ifconfig        This device's interfaces and addresses (the guest
//                    can't list them itself), in the BSD format rootshell
//                    and siboot-pair read: `ifconfig en0 > ifconfig.txt`.
//

#ifndef ISHXOffloads_h
#define ISHXOffloads_h

/// Register every iSHX offload. Call once, with the other
/// *_offload_register() calls, before the guest runs.
void ishx_offloads_register(void);

#endif /* ISHXOffloads_h */
