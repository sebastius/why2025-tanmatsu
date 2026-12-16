// Import an OpenSSH client config (~/.ssh/config) into the address book.
#pragma once
#include <stddef.h>
// Returns the number of hosts added (-1 on error); report gets a summary for the user.
int ssh_config_import(const char* path, char* report, size_t report_len);
