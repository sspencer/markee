#ifndef MARKEE_KEYCHAIN_H
#define MARKEE_KEYCHAIN_H

#include <stdbool.h>
#include <stddef.h>

/* True on platforms with native OS credential storage (macOS Keychain). */
bool markee_keychain_supported(void);

/* Read the stored Markee API Bearer token into out (NUL-terminated).
 * Returns true if a non-empty token was found, false otherwise. */
bool markee_keychain_get_token(char *out, size_t out_size);

/* Store or update the Markee API Bearer token in the OS Keychain.
 * Passing NULL or "" deletes any stored token. Returns true on success. */
bool markee_keychain_set_token(const char *token);

/* Delete any stored Markee API Bearer token from the OS Keychain.
 * Returns true if deleted or not present. */
bool markee_keychain_delete_token(void);

#endif /* MARKEE_KEYCHAIN_H */
