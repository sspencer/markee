#include "keychain.h"

#if !defined(__APPLE__)

bool markee_keychain_supported(void) {
    return false;
}

bool markee_keychain_get_token(char *out, size_t out_size) {
    if (out && out_size > 0) out[0] = '\0';
    return false;
}

bool markee_keychain_set_token(const char *token) {
    (void)token;
    return false;
}

bool markee_keychain_delete_token(void) {
    return false;
}

#else

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <string.h>

static CFStringRef kMarkeeKeychainService = CFSTR("com.markee.display");
static CFStringRef kMarkeeKeychainAccount = CFSTR("api-token");
static CFStringRef kMarkeeKeychainLabel   = CFSTR("Markee API Token");

static CFMutableDictionaryRef base_query(void) {
    CFMutableDictionaryRef q = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!q) return NULL;
    CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(q, kSecAttrService, kMarkeeKeychainService);
    CFDictionarySetValue(q, kSecAttrAccount, kMarkeeKeychainAccount);
    return q;
}

bool markee_keychain_supported(void) {
    return true;
}

bool markee_keychain_get_token(char *out, size_t out_size) {
    if (out && out_size > 0) out[0] = '\0';
    if (!out || out_size < 2) return false;

    CFMutableDictionaryRef q = base_query();
    if (!q) return false;
    CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);

    CFTypeRef result = NULL;
    OSStatus st = SecItemCopyMatching(q, &result);
    CFRelease(q);
    if (st != errSecSuccess || !result) {
        if (result) CFRelease(result);
        return false;
    }

    bool ok = false;
    if (CFGetTypeID(result) == CFDataGetTypeID()) {
        CFDataRef data = (CFDataRef)result;
        CFIndex len = CFDataGetLength(data);
        if (len > 0 && (size_t)len < out_size) {
            memcpy(out, CFDataGetBytePtr(data), (size_t)len);
            out[len] = '\0';
            ok = true;
        }
    }
    CFRelease(result);
    return ok;
}

bool markee_keychain_delete_token(void) {
    CFMutableDictionaryRef q = base_query();
    if (!q) return false;
    OSStatus st = SecItemDelete(q);
    CFRelease(q);
    return st == errSecSuccess || st == errSecItemNotFound;
}

bool markee_keychain_set_token(const char *token) {
    if (!token || !*token) {
        return markee_keychain_delete_token();
    }

    size_t len = strlen(token);
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)token, (CFIndex)len);
    if (!data) return false;

    CFMutableDictionaryRef q = base_query();
    if (!q) {
        CFRelease(data);
        return false;
    }

    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!attrs) {
        CFRelease(q);
        CFRelease(data);
        return false;
    }
    CFDictionarySetValue(attrs, kSecValueData, data);
    CFDictionarySetValue(attrs, kSecAttrLabel, kMarkeeKeychainLabel);

    OSStatus st = SecItemUpdate(q, attrs);
    CFRelease(attrs);

    if (st == errSecItemNotFound) {
        CFDictionarySetValue(q, kSecValueData, data);
        CFDictionarySetValue(q, kSecAttrLabel, kMarkeeKeychainLabel);
        CFDictionarySetValue(q, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlock);
        st = SecItemAdd(q, NULL);
    }

    CFRelease(q);
    CFRelease(data);
    return st == errSecSuccess;
}

#endif
