/*
 Makes an unmodified mailsync trust the harness's throwaway CA, without adding it to a system trust
 store. Preloaded into the engine (LD_PRELOAD / DYLD_INSERT_LIBRARIES) by harness/tls. Certificate
 chains, hostnames and, on macOS, the engine's SecTrust check are all still evaluated.

 The libcurl calls are declared here so that building this needs no libcurl headers.
*/
#define _GNU_SOURCE   // RTLD_NEXT
#include <stdlib.h>
#include <string.h>

#define CURLOPT_CAINFO 10065
typedef int (*setopt_fn)(void *, int, ...);
typedef int (*perform_fn)(void *);

#if __APPLE__
#include <Security/Security.h>

extern int curl_easy_setopt(void *, int, ...);
extern int curl_easy_perform(void *);

#define INTERPOSE(replacement, original) \
    __attribute__((used, section("__DATA,__interpose"))) static const struct { const void *r, *o; } \
    interpose_##original = {(const void *)replacement, (const void *)original}

static int perform_trusting_test_ca(void * handle) {
    curl_easy_setopt(handle, CURLOPT_CAINFO, getenv("HARNESS_CA_PEM"));
    return curl_easy_perform(handle);
}
INTERPOSE(perform_trusting_test_ca, curl_easy_perform);

static OSStatus create_trusting_test_ca(CFTypeRef certificates, CFTypeRef policies, SecTrustRef * trust) {
    OSStatus status = SecTrustCreateWithCertificates(certificates, policies, trust);
    if (status != errSecSuccess) return status;
    const char * path = getenv("HARNESS_CA_DER");
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CFReadStreamRef stream = CFReadStreamCreateWithFile(NULL, url);
    UInt8 bytes[8192];
    CFIndex length = CFReadStreamOpen(stream) ? CFReadStreamRead(stream, bytes, sizeof(bytes)) : 0;
    CFDataRef der = CFDataCreate(NULL, bytes, length > 0 ? length : 0);
    SecCertificateRef root = SecCertificateCreateWithData(NULL, der);
    if (root != NULL) {
        CFArrayRef anchors = CFArrayCreate(NULL, (const void **)&root, 1, &kCFTypeArrayCallBacks);
        SecTrustSetAnchorCertificates(*trust, anchors);
        SecTrustSetAnchorCertificatesOnly(*trust, false);
        CFRelease(anchors);
        CFRelease(root);
    }
    CFRelease(der);
    CFRelease(stream);
    CFRelease(url);
    return status;
}
INTERPOSE(create_trusting_test_ca, SecTrustCreateWithCertificates);

#else
#include <dlfcn.h>

int curl_easy_perform(void * handle) {
    setopt_fn setopt = (setopt_fn)dlsym(RTLD_NEXT, "curl_easy_setopt");
    perform_fn perform = (perform_fn)dlsym(RTLD_NEXT, "curl_easy_perform");
    setopt(handle, CURLOPT_CAINFO, getenv("HARNESS_CA_PEM"));
    return perform(handle);
}
#endif
