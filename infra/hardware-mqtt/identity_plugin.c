/* Broker trust boundary only: certificate ACLs and attested ingress envelopes.
 * No device policy, schedule, database, signing key or network I/O here.
 * Requires Mosquitto 2.1.x plugin ABI 5 and its OpenSSL ABI.
 */
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <mosquitto.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define MAX_ROWS 100000
struct grant { char fingerprint[65], principal[81]; };
static struct grant *grants;
static size_t grant_count;
static struct stat loaded;
static char *auth_file;
static char environment[12];
static mosquitto_plugin_id_t *plugin_id;

static int compare(const void *a, const void *b) {
    return strcmp(((const struct grant *)a)->fingerprint, ((const struct grant *)b)->fingerprint);
}
static bool hex_id(const char *s) {
    if (strlen(s) != 64) return false;
    for (size_t i=0; i<64; ++i) if (!strchr("0123456789abcdef", s[i])) return false;
    return true;
}
static bool uuid_text(const char *s) {
    if (strlen(s) != 36) return false;
    for (size_t i=0; i<36; ++i) {
        if (i==8 || i==13 || i==18 || i==23) { if (s[i]!='-') return false; }
        else if (!strchr("0123456789abcdef", s[i])) return false;
    }
    return true;
}
static void clear_grants(void) { free(grants); grants=NULL; grant_count=0; memset(&loaded,0,sizeof(loaded)); }
static bool load_grants(void) {
    struct stat current;
    if (stat(auth_file,&current) || !S_ISREG(current.st_mode) || current.st_size>16000000 ||
        (current.st_mode & 0022)) { clear_grants(); return false; }
#ifdef __APPLE__
    bool same_time = current.st_mtimespec.tv_sec==loaded.st_mtimespec.tv_sec && current.st_mtimespec.tv_nsec==loaded.st_mtimespec.tv_nsec;
#else
    bool same_time = current.st_mtim.tv_sec==loaded.st_mtim.tv_sec && current.st_mtim.tv_nsec==loaded.st_mtim.tv_nsec;
#endif
    if (grants && current.st_ino==loaded.st_ino && current.st_size==loaded.st_size && same_time) return true;
    FILE *file=fopen(auth_file,"r");
    if (!file) { clear_grants(); return false; }
    size_t count=0, capacity=64;
    struct grant *next=calloc(capacity,sizeof(*next));
    char line[160]; bool valid=next!=NULL;
    while (valid && fgets(line,sizeof(line),file)) {
        struct grant item={0}; char extra;
        if (sscanf(line,"%64s %80s %c",item.fingerprint,item.principal,&extra)!=2 || !hex_id(item.fingerprint)) { valid=false; break; }
        char prefix[40]; snprintf(prefix,sizeof(prefix),"vendistri-%s-",environment);
        if (strcmp(item.principal,"service") && (strncmp(item.principal,prefix,strlen(prefix)) || !uuid_text(item.principal+strlen(prefix)))) { valid=false; break; }
        if (count==MAX_ROWS) { valid=false; break; }
        if (count==capacity) {
            capacity*=2; struct grant *grown=realloc(next,capacity*sizeof(*next));
            if (!grown) { valid=false; break; } next=grown;
        }
        next[count++]=item;
    }
    if (ferror(file)) valid=false;
    fclose(file);
    if (valid) {
        qsort(next,count,sizeof(*next),compare);
        for (size_t i=1; i<count; ++i) if (!compare(&next[i-1],&next[i])) valid=false;
    }
    clear_grants();
    if (!valid) { free(next); return false; }
    grants=next; grant_count=count; loaded=current; return true;
}
static bool peer(struct mosquitto *client, struct grant *identity) {
    if (!client || !load_grants()) return false;
    X509 *certificate=mosquitto_client_certificate(client);
    if (!certificate) return false;
    unsigned char digest[EVP_MAX_MD_SIZE]; unsigned int length=0;
    time_t now=time(NULL);
    int before=ASN1_TIME_cmp_time_t(X509_get0_notBefore(certificate),now);
    int after=ASN1_TIME_cmp_time_t(X509_get0_notAfter(certificate),now);
    bool valid=(before==-1 || before==0) && after==1 && X509_digest(certificate,EVP_sha256(),digest,&length)==1 && length==32;
    X509_free(certificate);
    if (!valid) return false;
    struct grant key={0};
    for (size_t i=0;i<32;++i) snprintf(key.fingerprint+2*i,3,"%02x",digest[i]);
    struct grant *found=bsearch(&key,grants,grant_count,sizeof(*grants),compare);
    const char *id=mosquitto_client_id(client);
    if (!found || !id) return false;
    if (!strcmp(found->principal,"service")) {
        char prefix[48]; snprintf(prefix,sizeof(prefix),"vendistri-%s-service-",environment);
        if (strncmp(id,prefix,strlen(prefix)) || strlen(id)>80) return false;
    } else if (strcmp(id,found->principal)) return false;
    *identity=*found; return true;
}
static int authenticate(int event, void *data, void *userdata) {
    (void)event;(void)userdata;
    struct mosquitto_evt_basic_auth *request=data;struct grant identity;
    if (!peer(request->client,&identity) || !request->username || strcmp(request->username,identity.principal)) return MOSQ_ERR_AUTH;
    return MOSQ_ERR_SUCCESS;
}
static bool offline_ingress(struct mosquitto *client) {
    const char *id=mosquitto_client_id(client), *name=mosquitto_client_username(client);
    char expected[64];snprintf(expected,sizeof(expected),"vendistri-%s-service-ingress",environment);
    if (!id || strcmp(id,expected) || !name || strcmp(name,"service")) return false;
    X509 *certificate=mosquitto_client_certificate(client);
    if (certificate) { X509_free(certificate);return false; }
    /* Persist a queue only for the previously authenticated service session.
     * This never grants a connected client access; reconnect authenticates its
     * current fingerprint before it can take over/read this session. */
    return true;
}
static int acl(int event, void *data, void *userdata) {
    (void)event; (void)userdata;
    struct mosquitto_evt_acl_check *request=data; struct grant identity;
    if (request->access==MOSQ_ACL_READ && offline_ingress(request->client)) {
        char filter[64];snprintf(filter,sizeof(filter),"vendistri/%s/v1/devices/+/up",environment);
        bool matches=false;
        if (mosquitto_topic_matches_sub(filter,request->topic,&matches)==MOSQ_ERR_SUCCESS && matches && !request->retain) return MOSQ_ERR_SUCCESS;
    }
    if (!peer(request->client,&identity) || request->retain || request->qos>1) return MOSQ_ERR_ACL_DENIED;
    char up[128],down[128];
    if (!strcmp(identity.principal,"service")) {
        snprintf(up,sizeof(up),"vendistri/%s/v1/devices/+/up",environment);
        if (request->access==MOSQ_ACL_SUBSCRIBE && !strcmp(request->topic,up)) return MOSQ_ERR_SUCCESS;
        char prefix[64]; snprintf(prefix,sizeof(prefix),"vendistri/%s/v1/devices/",environment);
        size_t n=strlen(prefix); const char *topic=request->topic;
        if (strncmp(topic,prefix,n) || strlen(topic)<n+36+3) return MOSQ_ERR_ACL_DENIED;
        char unit[37]; memcpy(unit,topic+n,36);unit[36]=0;
        if (!uuid_text(unit)) return MOSQ_ERR_ACL_DENIED;
        if (request->access==MOSQ_ACL_READ && !strcmp(topic+n+36,"/up")) return MOSQ_ERR_SUCCESS;
        if (request->access==MOSQ_ACL_WRITE && !strcmp(topic+n+36,"/down") && request->payloadlen<=36864) return MOSQ_ERR_SUCCESS;
        return MOSQ_ERR_ACL_DENIED;
    }
    const char *unit=identity.principal+strlen("vendistri-")+strlen(environment)+1;
    snprintf(up,sizeof(up),"vendistri/%s/v1/devices/%s/up",environment,unit);
    snprintf(down,sizeof(down),"vendistri/%s/v1/devices/%s/down",environment,unit);
    if (request->access==MOSQ_ACL_WRITE && !strcmp(request->topic,up) && request->payloadlen<=4096 && request->qos==1) return MOSQ_ERR_SUCCESS;
    if ((request->access==MOSQ_ACL_READ || request->access==MOSQ_ACL_SUBSCRIBE) && !strcmp(request->topic,down)) return MOSQ_ERR_SUCCESS;
    return MOSQ_ERR_ACL_DENIED;
}
static int message(int event, void *data, void *userdata) {
    (void)event;(void)userdata;
    struct mosquitto_evt_message *request=data; struct grant identity;
    if (!peer(request->client,&identity)) return MOSQ_ERR_ACL_DENIED;
    if (!strcmp(identity.principal,"service")) return MOSQ_ERR_SUCCESS;
    if (request->payloadlen>4096 || request->qos!=1 || request->retain) return MOSQ_ERR_ACL_DENIED;
    char encoded[5465];
    int length=EVP_EncodeBlock((unsigned char *)encoded,request->payload,(int)request->payloadlen);
    if (length<0 || length>5464) return MOSQ_ERR_UNKNOWN;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME,&now)) return MOSQ_ERR_UNKNOWN;
    char *envelope=mosquitto_malloc(8193);
    if (!envelope) return MOSQ_ERR_NOMEM;
    int size=snprintf(envelope,8193,"{\"topic\":\"%s\",\"clientId\":\"%s\",\"certificateId\":\"%s\",\"observedAt\":%lld,\"payload\":\"%s\"}",
        request->topic,identity.principal,identity.fingerprint,(long long)now.tv_sec*1000+now.tv_nsec/1000000,encoded);
    if (size<0 || size>8192) { mosquitto_free(envelope); return MOSQ_ERR_UNKNOWN; }
    /* Mosquitto owns/frees the original payload when this pointer changes. */
    request->payload=envelope;request->payloadlen=(uint32_t)size;
    return MOSQ_ERR_SUCCESS;
}
mosq_plugin_EXPORT int mosquitto_plugin_version(int count,const int *versions) {
    for (int i=0;i<count;++i) if (versions[i]==5) return 5;
    return -1;
}
mosq_plugin_EXPORT int mosquitto_plugin_init(mosquitto_plugin_id_t *id,void **userdata,struct mosquitto_opt *options,int count) {
    (void)userdata; plugin_id=id;
    for (int i=0;i<count;++i) {
        if (!strcmp(options[i].key,"authorization_file")) auth_file=strdup(options[i].value);
        else if (!strcmp(options[i].key,"environment") && strlen(options[i].value)<sizeof(environment)) strcpy(environment,options[i].value);
        else return MOSQ_ERR_INVAL;
    }
    if (!auth_file || (strcmp(environment,"development") && strcmp(environment,"testing") && strcmp(environment,"production")) || !load_grants()) return MOSQ_ERR_INVAL;
    int result=mosquitto_callback_register(id,MOSQ_EVT_BASIC_AUTH,authenticate,NULL,NULL);
    if (!result) result=mosquitto_callback_register(id,MOSQ_EVT_ACL_CHECK,acl,NULL,NULL);
    if (!result) result=mosquitto_callback_register(id,MOSQ_EVT_MESSAGE_IN,message,NULL,NULL);
    return result;
}
mosq_plugin_EXPORT int mosquitto_plugin_cleanup(void *userdata,struct mosquitto_opt *options,int count) {
    (void)userdata;(void)options;(void)count;
    mosquitto_callback_unregister(plugin_id,MOSQ_EVT_BASIC_AUTH,authenticate,NULL);
    mosquitto_callback_unregister(plugin_id,MOSQ_EVT_ACL_CHECK,acl,NULL);
    mosquitto_callback_unregister(plugin_id,MOSQ_EVT_MESSAGE_IN,message,NULL);
    clear_grants();free(auth_file);auth_file=NULL;return MOSQ_ERR_SUCCESS;
}
