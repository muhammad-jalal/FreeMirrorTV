/*
 * FreeMirror TV - minimal dns_sd.h replacement for Android.
 *
 * UxPlay's dnssd backend (lib/dns_sd/dns_sd.c) is written against Apple's
 * dns_sd.h API. Android does not expose mDNSResponder to apps, so this shim
 * implements the small subset UxPlay uses:
 *   - TXTRecord* helpers are implemented for real (the TXT bytes are also used
 *     by the /info handler inside UxPlay).
 *   - DNSServiceRegister / DNSServiceRefDeallocate forward to hooks that the
 *     JNI bridge installs; the Kotlin side publishes the services with
 *     Android's NsdManager (system mDNS daemon).
 */
#ifndef FREEMIRROR_DNS_SD_H
#define FREEMIRROR_DNS_SD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _DNSServiceRef_t *DNSServiceRef;
typedef union _TXTRecordRef_t { char PrivateData[16]; char *ForceNaturalAlignment; } TXTRecordRef;
typedef uint32_t DNSServiceFlags;
typedef int32_t  DNSServiceErrorType;

enum {
    kDNSServiceErr_NoError        = 0,
    kDNSServiceErr_Unknown        = -65537,
    kDNSServiceErr_NoMemory       = -65539,
    kDNSServiceErr_BadParam       = -65540,
    kDNSServiceErr_NameConflict   = -65548,
    kDNSServiceErr_Invalid        = -65549,
    kDNSServiceErr_ServiceNotRunning = -65563
};

typedef void (*DNSServiceRegisterReply)(DNSServiceRef sdRef, DNSServiceFlags flags,
                                        DNSServiceErrorType errorCode, const char *name,
                                        const char *regtype, const char *domain, void *context);

DNSServiceErrorType DNSServiceRegister(DNSServiceRef *sdRef, DNSServiceFlags flags,
                                       uint32_t interfaceIndex, const char *name,
                                       const char *regtype, const char *domain,
                                       const char *host, uint16_t port /* network byte order */,
                                       uint16_t txtLen, const void *txtRecord,
                                       DNSServiceRegisterReply callBack, void *context);
void DNSServiceRefDeallocate(DNSServiceRef sdRef);
int DNSServiceRefSockFD(DNSServiceRef sdRef);
DNSServiceErrorType DNSServiceProcessResult(DNSServiceRef sdRef);

void TXTRecordCreate(TXTRecordRef *txtRecord, uint16_t bufferLen, void *buffer);
void TXTRecordDeallocate(TXTRecordRef *txtRecord);
DNSServiceErrorType TXTRecordSetValue(TXTRecordRef *txtRecord, const char *key,
                                      uint8_t valueSize, const void *value);
uint16_t TXTRecordGetLength(const TXTRecordRef *txtRecord);
const void *TXTRecordGetBytesPtr(const TXTRecordRef *txtRecord);

/* ---- hooks installed by the JNI bridge ---- */
typedef int  (*android_mdns_register_fn)(int service_id, const char *name, const char *regtype,
                                         uint16_t port_host_order, const uint8_t *txt, uint16_t txt_len);
typedef void (*android_mdns_unregister_fn)(int service_id);
void android_dns_sd_set_hooks(android_mdns_register_fn reg, android_mdns_unregister_fn unreg);

#ifdef __cplusplus
}
#endif

#endif /* FREEMIRROR_DNS_SD_H */
