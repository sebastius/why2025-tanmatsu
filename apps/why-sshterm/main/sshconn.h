#pragma once
#include <stdbool.h>
#include "store.h"

void ssh_global_init(void);
// Open an interactive terminal session to the host (blocks until it ends).
void ssh_run_session(const host_t* host);
// Log in (password if needed) and add the public key to ~/.ssh/authorized_keys.
void ssh_install_key(const host_t* host, const char* key_name);
// Generate an Ed25519 key pair in the key folder. passphrase may be "" for none.
bool ssh_generate_key(const char* name, const char* comment, const char* passphrase, char* err, int err_len);
// "SHA256:..." fingerprint of a stored public key
bool ssh_key_fingerprint(const char* name, char* out, int len);
// Remove a host's entries from known_hosts
bool ssh_forget_host(const host_t* host);
