// SFTP file browser: remote files to and from the SD card.
#pragma once
#include "session.h"
#include "store.h"

void sftp_browse_session(session_t* s);  // over an open SSH session
void sftp_browse_host(const host_t* h);  // its own connection
