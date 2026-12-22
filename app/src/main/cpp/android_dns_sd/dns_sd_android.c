/*
 * FreeMirror TV - Android implementation of the dns_sd.h subset used by UxPlay.
 * See dns_sd.h in this directory.
 */
#include "dns_sd.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ------------------------------------------------------------------ */
/* TXT records (RFC 6763 section 6: length-prefixed "key=value" strings) */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *buf;
    uint16_t len;
    uint16_t cap;
} txt_impl_t;

static txt_impl_t **txt_slot(const TXTRecordRef *ref) {
    return (txt_impl_t **) &((TXTRecordRef *) ref)->ForceNaturalAlignment;
}

void TXTRecordCreate(TXTRecordRef *txtRecord, uint16_t bufferLen, void *buffer) {
    (void) bufferLen;
    (void) buffer; /* always allocate dynamically */
    memset(txtRecord, 0, sizeof(*txtRecord));
    *txt_slot(txtRecord) = (txt_impl_t *) calloc(1, sizeof(txt_impl_t));
}

void TXTRecordDeallocate(TXTRecordRef *txtRecord) {
    txt_impl_t *t = *txt_slot(txtRecord);
    if (t) {
        free(t->buf);
        free(t);
    }
    *txt_slot(txtRecord) = NULL;
}

static int txt_find(txt_impl_t *t, const char *key, uint16_t *pos, uint16_t *itemlen) {
    size_t klen = strlen(key);
    uint16_t p = 0;
    while (p < t->len) {
        uint8_t l = t->buf[p];
        const char *item = (const char *) &t->buf[p + 1];
        if (l >= klen && strncasecmp(item, key, klen) == 0 && (l == klen || item[klen] == '=')) {
            *pos = p;
            *itemlen = (uint16_t) (l + 1);
            return 1;
        }
        p = (uint16_t) (p + 1 + l);
    }
    return 0;
}

DNSServiceErrorType TXTRecordSetValue(TXTRecordRef *txtRecord, const char *key,
                                      uint8_t valueSize, const void *value) {
    txt_impl_t *t = *txt_slot(txtRecord);
    if (!t || !key) return kDNSServiceErr_BadParam;
    size_t klen = strlen(key);
    size_t item = klen + (value ? 1 + valueSize : 0);
    if (klen == 0 || item > 255) return kDNSServiceErr_Invalid;

    /* remove an existing entry with the same key */
    uint16_t pos, ilen;
    if (txt_find(t, key, &pos, &ilen)) {
        memmove(t->buf + pos, t->buf + pos + ilen, t->len - pos - ilen);
        t->len = (uint16_t) (t->len - ilen);
    }
    if ((size_t) t->len + 1 + item > 0xFFFF) return kDNSServiceErr_NoMemory;
    if (t->len + 1 + item > t->cap) {
        size_t ncap = (t->cap ? t->cap * 2 : 256);
        while (ncap < t->len + 1 + item) ncap *= 2;
        if (ncap > 0xFFFF) ncap = 0xFFFF;
        uint8_t *nb = (uint8_t *) realloc(t->buf, ncap);
        if (!nb) return kDNSServiceErr_NoMemory;
        t->buf = nb;
        t->cap = (uint16_t) ncap;
    }
    uint8_t *p = t->buf + t->len;
    *p++ = (uint8_t) item;
    memcpy(p, key, klen);
    p += klen;
    if (value) {
        *p++ = '=';
        memcpy(p, value, valueSize);
    }
    t->len = (uint16_t) (t->len + 1 + item);
    return kDNSServiceErr_NoError;
}

uint16_t TXTRecordGetLength(const TXTRecordRef *txtRecord) {
    txt_impl_t *t = *txt_slot(txtRecord);
    return t ? t->len : 0;
}

const void *TXTRecordGetBytesPtr(const TXTRecordRef *txtRecord) {
    txt_impl_t *t = *txt_slot(txtRecord);
    return t ? t->buf : NULL;
}

/* ------------------------------------------------------------------ */
/* Service registration -> NsdManager (via JNI hooks)                  */
/* ------------------------------------------------------------------ */

struct _DNSServiceRef_t {
    int id;
};

static android_mdns_register_fn g_reg = NULL;
static android_mdns_unregister_fn g_unreg = NULL;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_next_id = 1;

void android_dns_sd_set_hooks(android_mdns_register_fn reg, android_mdns_unregister_fn unreg) {
    pthread_mutex_lock(&g_lock);
    g_reg = reg;
    g_unreg = unreg;
    pthread_mutex_unlock(&g_lock);
}

DNSServiceErrorType DNSServiceRegister(DNSServiceRef *sdRef, DNSServiceFlags flags,
                                       uint32_t interfaceIndex, const char *name,
                                       const char *regtype, const char *domain,
                                       const char *host, uint16_t port,
                                       uint16_t txtLen, const void *txtRecord,
                                       DNSServiceRegisterReply callBack, void *context) {
    (void) flags; (void) interfaceIndex; (void) domain; (void) host; (void) callBack; (void) context;
    if (!sdRef || !name || !regtype) return kDNSServiceErr_BadParam;
    pthread_mutex_lock(&g_lock);
    android_mdns_register_fn reg = g_reg;
    int id = g_next_id++;
    pthread_mutex_unlock(&g_lock);
    if (!reg) return kDNSServiceErr_ServiceNotRunning;

    struct _DNSServiceRef_t *ref = (struct _DNSServiceRef_t *) calloc(1, sizeof(*ref));
    if (!ref) return kDNSServiceErr_NoMemory;
    ref->id = id;
    int rc = reg(id, name, regtype, ntohs(port), (const uint8_t *) txtRecord, txtLen);
    if (rc != 0) {
        free(ref);
        return kDNSServiceErr_Unknown;
    }
    *sdRef = ref;
    return kDNSServiceErr_NoError;
}

void DNSServiceRefDeallocate(DNSServiceRef sdRef) {
    if (!sdRef) return;
    pthread_mutex_lock(&g_lock);
    android_mdns_unregister_fn unreg = g_unreg;
    pthread_mutex_unlock(&g_lock);
    if (unreg) unreg(sdRef->id);
    free(sdRef);
}

int DNSServiceRefSockFD(DNSServiceRef sdRef) {
    (void) sdRef;
    return -1; /* nothing to poll: NsdManager runs in the system daemon */
}

DNSServiceErrorType DNSServiceProcessResult(DNSServiceRef sdRef) {
    (void) sdRef;
    return kDNSServiceErr_NoError;
}
