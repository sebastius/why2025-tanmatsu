#pragma once
#include <stdbool.h>
#include "store.h"

void ssh_global_init(void);
// SSH sessions are opened with session_open() (session.h).
// The libssh session (ssh_session) behind an open SSH session, NULL for other kinds.
struct session;
void* ssh_conn_handle(struct session* s);
// A logged-in libssh session of its own (ssh_session), or NULL after telling the user why not.
void* ssh_open_plain(const host_t* host);
// Import a private key file (OpenSSH, PEM: Ed25519, ECDSA, RSA) under name; asks for its passphrase if needed.
bool ssh_import_key(const char* path, const char* name, char* err, int err_len);
// Log in (password if needed) and add the public key to ~/.ssh/authorized_keys.
void ssh_install_key(const host_t* host, const char* key_name);
// Generate an Ed25519 key pair in the key folder. passphrase may be "" for none.
bool ssh_generate_key(const char* name, const char* comment, const char* passphrase, char* err, int err_len);
// "SHA256:..." fingerprint of a stored public key
bool ssh_key_fingerprint(const char* name, char* out, int len);
// Remove a host's entries from known_hosts
bool ssh_forget_host(const host_t* host);
