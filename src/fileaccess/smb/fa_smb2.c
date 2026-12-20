/*
 *  Copyright (C) 2007-2015 Lonelycoder AB
 *  Copyright (C) 2026 Movian Next Contributors
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(PLATFORM_PS3) || defined(__PPU__) || defined(PS3)
#include <sys/time.h>
#include <net/poll.h>
#else
#include <poll.h>
#endif

#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
#include <smb2/libsmb2-raw.h>

#include "main.h"
#include "fileaccess/fileaccess.h"
#include "fileaccess/fa_proto.h"
#include "keyring.h"
#include "networking/net.h"
#include "misc/str.h"
#include "misc/callout.h"
#include "misc/minmax.h"
#include "usage.h"
#include "nmb.h"

#define SMB_DEFAULT_PORT        445
#define SMB2_IO_TIMEOUT_SEC     20
#define SMB2_BG_TIMEOUT_SEC     6
#define SMB2_POOL_IDLE_US       (60LL * 1000000LL)
#define SMB2_CLEANUP_INTERVAL   30
#define SMB2_MIN_CHUNK_SIZE     4096U
/* Cap per-read PDU size at 256 KB to keep transient libsmb2 heap buffers bounded on PS3 */
#define SMB2_MAX_CHUNK_SIZE     (256U * 1024U)
/* Cap concurrent non-interactive (thumbnail/probe) file sockets to protect PS3 sys_net */
#define SMB2_MAX_BG_OPEN_FILES  3

#define SMBTRACE(x, ...) do {                                   \
    if(gconf.enable_smb_debug)                                  \
      tracelog(0, TRACE_DEBUG, "SMB2", x, ##__VA_ARGS__);       \
  } while(0)

/**
 * Parsed components of an smb:// URL.
 */
typedef struct smb2_parsed_url {
  char hostname[128];
  int port;
  char share[256];
  char relpath[512];
  char auth_user[128];
  char auth_pass[128];
  char base_url[384];
} smb2_parsed_url_t;

/**
 * Pooled SMB2 session entry for short-lived metadata and directory operations.
 */
typedef struct smb2_session {
  LIST_ENTRY(smb2_session) s_link;
  hts_mutex_t s_mutex;
  struct smb2_context *s_smb2;
  char *s_hostname;
  char *s_share;
  int s_port;
  int s_refcount;
  int s_broken;
  int64_t s_last_used;
} smb2_session_t;

/**
 * Open SMB2 file handle bound to a dedicated context for lock-free streaming.
 */
typedef struct smb2_file {
  fa_handle_t h;
  struct smb2_context *sf_smb2;
  struct smb2fh *sf_fh;
  cancellable_t *sf_cancellable;
  uint64_t sf_pos;
  uint64_t sf_file_size;
  uint32_t sf_max_read;
  uint32_t sf_max_write;
  int sf_is_bg;
  int sf_broken;
} smb2_file_t;

/**
 * Heap-allocated completion state for cancellable async SMB2 PDUs.
 * If cancelled before the server replies, the caller marks aborted = 1 so
 * smb2_destroy_context()'s SMB2_STATUS_SHUTDOWN flush frees it safely.
 */
typedef struct smb2_async_op_state {
  int done;
  int aborted;
  int status;
} smb2_async_op_state_t;

static LIST_HEAD(, smb2_session) smb2_sessions;
static hts_mutex_t smb2_pool_mutex;
static hts_mutex_t smb2_bg_mutex;
static hts_cond_t smb2_bg_cond;
static int smb2_bg_open_count;
static callout_t smb2_cleanup_timer;

/**
 * Acquire a concurrency slot for background (FA_NON_INTERACTIVE) SMB2 file opens.
 * Polls cancellation every 100 ms so rapid UI scrolling drops queued opens cleanly.
 */
static int
smb2_bg_acquire(cancellable_t *c)
{
  hts_mutex_lock(&smb2_bg_mutex);
  while(smb2_bg_open_count >= SMB2_MAX_BG_OPEN_FILES) {
    if(cancellable_is_cancelled(c)) {
      hts_mutex_unlock(&smb2_bg_mutex);
      return -1;
    }
    hts_cond_wait_timeout(&smb2_bg_cond, &smb2_bg_mutex, 100);
  }
  if(cancellable_is_cancelled(c)) {
    hts_mutex_unlock(&smb2_bg_mutex);
    return -1;
  }
  smb2_bg_open_count++;
  hts_mutex_unlock(&smb2_bg_mutex);
  return 0;
}

/**
 * Release a background SMB2 file-open slot and wake one waiting worker.
 */
static void
smb2_bg_release(void)
{
  hts_mutex_lock(&smb2_bg_mutex);
  if(smb2_bg_open_count > 0)
    smb2_bg_open_count--;
  hts_cond_signal(&smb2_bg_cond);
  hts_mutex_unlock(&smb2_bg_mutex);
}

/**
 * Normalize slashes and trim leading/trailing separators for libsmb2 paths.
 */
static void
normalize_relpath(char *dst, size_t dstlen, const char *src)
{
  size_t i = 0;

  if(src == NULL) {
    if(dstlen > 0)
      dst[0] = '\0';
    return;
  }

  while(*src == '/' || *src == '\\')
    src++;

  while(*src != '\0' && i + 1 < dstlen) {
    char c = (*src == '\\') ? '/' : *src;
    /* Collapse consecutive separators into a single slash. */
    if(c == '/' && i > 0 && dst[i - 1] == '/') {
      src++;
      continue;
    }
    dst[i++] = c;
    src++;
  }

  while(i > 0 && dst[i - 1] == '/')
    i--;

  dst[i] = '\0';
}

/**
 * Parse smb://[user[:pass]@]host[:port][/share[/relpath]] into structured fields.
 */
static int
smb2_parse_movian_url(const char *url, smb2_parsed_url_t *out,
                      char *errbuf, size_t errlen)
{
  char auth[256];
  char path[768];
  const char *p;
  const char *slash;

  memset(out, 0, sizeof(*out));
  auth[0] = '\0';
  path[0] = '\0';
  out->port = -1;

  url_split(NULL, 0, auth, sizeof(auth),
            out->hostname, sizeof(out->hostname),
            &out->port, path, sizeof(path), url);

  if(out->hostname[0] == '\0') {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Missing hostname in SMB URL");
    return -1;
  }

  if(out->port <= 0)
    out->port = SMB_DEFAULT_PORT;

  if(auth[0] != '\0') {
    char *colon = strchr(auth, ':');
    if(colon != NULL) {
      *colon = '\0';
      snprintf(out->auth_user, sizeof(out->auth_user), "%s", auth);
      snprintf(out->auth_pass, sizeof(out->auth_pass), "%s", colon + 1);
      *colon = ':';
    } else {
      snprintf(out->auth_user, sizeof(out->auth_user), "%s", auth);
    }
  }

  p = path;
  while(*p == '/')
    p++;

  if(*p != '\0') {
    slash = strchr(p, '/');
    if(slash != NULL) {
      size_t slen = (size_t)(slash - p);
      if(slen >= sizeof(out->share))
        slen = sizeof(out->share) - 1;
      memcpy(out->share, p, slen);
      out->share[slen] = '\0';
      normalize_relpath(out->relpath, sizeof(out->relpath), slash + 1);
    } else {
      snprintf(out->share, sizeof(out->share), "%s", p);
    }
  }

  if(auth[0] != '\0' && out->port != SMB_DEFAULT_PORT) {
    snprintf(out->base_url, sizeof(out->base_url), "smb://%s@%s:%d",
             auth, out->hostname, out->port);
  } else if(auth[0] != '\0') {
    snprintf(out->base_url, sizeof(out->base_url), "smb://%s@%s",
             auth, out->hostname);
  } else if(out->port != SMB_DEFAULT_PORT) {
    snprintf(out->base_url, sizeof(out->base_url), "smb://%s:%d",
             out->hostname, out->port);
  } else {
    snprintf(out->base_url, sizeof(out->base_url), "smb://%s",
             out->hostname);
  }

  return 0;
}

/**
 * Resolve hostname to an IPv4[:port] string because PSL1GHT libsmb2 uses inet_addr().
 */
static int
smb2_resolve_server(const char *hostname, int port,
                    char *server_buf, size_t server_buflen,
                    char *errbuf, size_t errlen)
{
  net_addr_t addr;
  const char *errmsg = NULL;
  const char *ipstr;

  memset(&addr, 0, sizeof(addr));

  if(net_resolve_numeric(hostname, &addr) != 0) {
    if(net_resolve(hostname, &addr, &errmsg) != 0) {
      if(strchr(hostname, '.') != NULL || nmb_resolve(hostname, &addr) != 0) {
        if(errbuf != NULL && errlen > 0) {
          snprintf(errbuf, errlen, "Unable to resolve %s%s%s",
                   hostname,
                   errmsg ? " -- " : "",
                   errmsg ? errmsg : "");
        }
        return -1;
      }
    }
  }

  ipstr = net_addr_str(&addr);
  if(port > 0 && port != SMB_DEFAULT_PORT)
    snprintf(server_buf, server_buflen, "%s:%d", ipstr, port);
  else
    snprintf(server_buf, server_buflen, "%s", ipstr);

  return 0;
}

/**
 * Return nonzero when an SMB2/errno failure indicates authentication or access denial.
 */
static int
smb2_is_auth_failure(struct smb2_context *smb2, int rc)
{
  uint32_t nt = (uint32_t)smb2_get_nterror(smb2);

  switch(nt) {
  case SMB2_STATUS_ACCESS_DENIED:
  case SMB2_STATUS_INVALID_ACCOUNT_NAME:
  case SMB2_STATUS_NO_SUCH_USER:
  case SMB2_STATUS_WRONG_PASSWORD:
  case SMB2_STATUS_ILL_FORMED_PASSWORD:
  case SMB2_STATUS_LOGON_FAILURE:
  case SMB2_STATUS_ACCOUNT_RESTRICTION:
  case SMB2_STATUS_INVALID_LOGON_HOURS:
  case SMB2_STATUS_INVALID_WORKSTATION:
  case SMB2_STATUS_PASSWORD_EXPIRED:
  case SMB2_STATUS_ACCOUNT_DISABLED:
  case SMB2_STATUS_LOGON_TYPE_NOT_GRANTED:
    return 1;
  default:
    break;
  }

  return (rc == -EACCES || rc == -EPERM);
}

/**
 * Return nonzero when an operation error indicates a dropped or broken transport socket.
 */
static int
smb2_is_transport_error(int rc)
{
  switch(rc) {
  case -ECONNRESET:
  case -EPIPE:
  case -ENOTCONN:
  case -ETIMEDOUT:
  case -ECONNABORTED:
  case -EBADF:
  case -EIO:
    return 1;
  default:
    return 0;
  }
}

/**
 * Map a libsmb2 negative errno / NTSTATUS failure to Movian fa_err_code_t.
 */
static fa_err_code_t
smb2_map_err(struct smb2_context *smb2, int rc)
{
  if(rc >= 0)
    return FAP_OK;

  if(smb2 != NULL && smb2_is_auth_failure(smb2, rc))
    return FAP_PERMISSION_DENIED;

  switch(rc) {
  case -ENOENT:
    return FAP_NOENT;
  case -EEXIST:
    return FAP_EXIST;
  case -ENOTSUP:
  case -ENOSYS:
    return FAP_NOT_SUPPORTED;
  case -EACCES:
  case -EPERM:
    return FAP_PERMISSION_DENIED;
  default:
    return FAP_ERROR;
  }
}

/**
 * Copy the libsmb2 diagnostic error string into errbuf when available.
 */
static void
smb2_copy_err(struct smb2_context *smb2, int rc, char *errbuf, size_t errlen)
{
  const char *msg;

  if(errbuf == NULL || errlen == 0)
    return;

  msg = (smb2 != NULL) ? smb2_get_error(smb2) : NULL;
  if(msg != NULL && msg[0] != '\0')
    snprintf(errbuf, errlen, "%s", msg);
  else if(rc < 0)
    snprintf(errbuf, errlen, "%s", strerror(-rc));
  else
    snprintf(errbuf, errlen, "Unknown SMB2 error");
}

/**
 * Perform one synchronous SMB2 connection and tree-connect attempt with explicit creds.
 */
static int
smb2_connect_once(const char *server_addr, const char *share,
                  const char *user, const char *password, const char *domain,
                  int timeout_sec, struct smb2_context **out_smb2,
                  int *out_is_auth, char *errbuf, size_t errlen)
{
  struct smb2_context *smb2;
  int rc;

  *out_smb2 = NULL;
  *out_is_auth = 0;

  smb2 = smb2_init_context();
  if(smb2 == NULL) {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Out of memory initializing SMB2 context");
    return -ENOMEM;
  }

  /* Allow SMB 2.02 through 3.1.1 and advertise signing without forcing seal. */
  smb2_set_version(smb2, SMB2_VERSION_ANY);
  smb2_set_security_mode(smb2, SMB2_NEGOTIATE_SIGNING_ENABLED);
  smb2_set_timeout(smb2, timeout_sec);
  smb2_set_workstation(smb2, "PS3");

  if(domain != NULL && domain[0] != '\0')
    smb2_set_domain(smb2, domain);

  smb2_set_password(smb2, password != NULL ? password : "");

  rc = smb2_connect_share(smb2, server_addr, share,
                          (user != NULL && user[0] != '\0') ? user : "guest");
  if(rc != 0) {
    *out_is_auth = smb2_is_auth_failure(smb2, rc);
    smb2_copy_err(smb2, rc, errbuf, errlen);
    SMBTRACE("Connect failed server=%s share=%s user=%s rc=%d auth=%d err=%s",
             server_addr, share, user ?: "guest", rc, *out_is_auth,
             errbuf ? errbuf : "");
    smb2_destroy_context(smb2);
    return rc;
  }

  SMBTRACE("Connected server=%s share=%s user=%s dialect=0x%04x",
           server_addr, share, user ?: "guest", smb2_get_dialect(smb2));

  *out_smb2 = smb2;
  return 0;
}

/**
 * Resolve credentials (URL -> keyring cache -> guest -> interactive keyring)
 * BEFORE opening TCP sockets so user typing never stalls an active handshake.
 */
static fa_err_code_t
smb2_connect_with_auth(const smb2_parsed_url_t *pu, const char *server_addr,
                       const char *target_share, int fa_flags,
                       cancellable_t *c, struct smb2_context **out_smb2,
                       char *errbuf, size_t errlen)
{
  char kr_id[256];
  char kr_source[256];
  char retry_buf[256];
  const char *retry_reason = NULL;
  char *user = NULL;
  char *pass = NULL;
  char *domain = NULL;
  struct smb2_context *smb2 = NULL;
  int timeout_sec = (fa_flags & FA_NON_INTERACTIVE) ?
    SMB2_BG_TIMEOUT_SEC : SMB2_IO_TIMEOUT_SEC;
  int is_auth = 0;
  int rc;

  *out_smb2 = NULL;

  if(cancellable_is_cancelled(c)) {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Cancelled");
    return FAP_ERROR;
  }

  /* 1. Try explicit credentials embedded in the URL first, if present. */
  if(pu->auth_user[0] != '\0') {
    rc = smb2_connect_once(server_addr, target_share,
                           pu->auth_user, pu->auth_pass, NULL,
                           timeout_sec, &smb2, &is_auth, errbuf, errlen);
    if(rc == 0) {
      *out_smb2 = smb2;
      return FAP_OK;
    }
    if(!is_auth)
      return FAP_ERROR;
    if(fa_flags & FA_NON_INTERACTIVE)
      return FAP_NEED_AUTH;
    snprintf(retry_buf, sizeof(retry_buf), "%s",
             (errbuf != NULL && errbuf[0] != '\0') ? errbuf : "Login failed");
    retry_reason = retry_buf;
  } else {
    snprintf(kr_id, sizeof(kr_id), "smb:connection:%s:%d",
             pu->hostname, pu->port);
    snprintf(kr_source, sizeof(kr_source), "Samba server '%s'", pu->hostname);

    /* 2. Check cached credentials without showing a popup yet. */
    int kr = keyring_lookup(kr_id, &user, &pass, &domain, NULL,
                            kr_source, NULL, 0);
    if(kr == 0) {
      rc = smb2_connect_once(server_addr, target_share,
                             user, pass, domain,
                             timeout_sec, &smb2, &is_auth, errbuf, errlen);
      free(user);
      free(pass);
      free(domain);
      user = pass = domain = NULL;

      if(rc == 0) {
        *out_smb2 = smb2;
        return FAP_OK;
      }
      if(!is_auth)
        return FAP_ERROR;
      if(fa_flags & FA_NON_INTERACTIVE)
        return FAP_NEED_AUTH;
      snprintf(retry_buf, sizeof(retry_buf), "%s",
               (errbuf != NULL && errbuf[0] != '\0') ? errbuf : "Login failed");
      retry_reason = retry_buf;
    } else {
      /* 3. Try anonymous/guest session once before prompting the user. */
      rc = smb2_connect_once(server_addr, target_share,
                             "guest", "", NULL,
                             timeout_sec, &smb2, &is_auth, errbuf, errlen);
      if(rc == 0) {
        *out_smb2 = smb2;
        return FAP_OK;
      }
      if(!is_auth)
        return FAP_ERROR;
      if(fa_flags & FA_NON_INTERACTIVE)
        return FAP_NEED_AUTH;
      retry_reason = "Login required";
    }
  }

  /* 4. Interactive keyring prompt loop, always querying before connecting. */
  snprintf(kr_id, sizeof(kr_id), "smb:connection:%s:%d",
           pu->hostname, pu->port);
  snprintf(kr_source, sizeof(kr_source), "Samba server '%s'", pu->hostname);

  while(1) {
    if(cancellable_is_cancelled(c)) {
      if(errbuf != NULL && errlen > 0)
        snprintf(errbuf, errlen, "Cancelled");
      return FAP_ERROR;
    }
    int kr = keyring_lookup(kr_id, &user, &pass, &domain, NULL,
                            kr_source, retry_reason,
                            KEYRING_QUERY_USER | KEYRING_SHOW_REMEMBER_ME |
                            KEYRING_REMEMBER_ME_SET);
    if(kr == -1) {
      if(errbuf != NULL && errlen > 0)
        snprintf(errbuf, errlen, "Authentication rejected by user");
      return FAP_ERROR;
    }

    rc = smb2_connect_once(server_addr, target_share,
                           user, pass, domain,
                           timeout_sec, &smb2, &is_auth, errbuf, errlen);
    free(user);
    free(pass);
    free(domain);
    user = pass = domain = NULL;

    if(rc == 0) {
      usage_event("SMB connect", 1, NULL);
      *out_smb2 = smb2;
      return FAP_OK;
    }

    if(!is_auth)
      return FAP_ERROR;

    snprintf(retry_buf, sizeof(retry_buf), "%s",
             (errbuf != NULL && errbuf[0] != '\0') ? errbuf : "Login failed");
    retry_reason = retry_buf;
  }
}

/**
 * Destroy an unreferenced pooled SMB2 session. Caller must hold smb2_pool_mutex.
 */
static void
smb2_session_destroy_locked(smb2_session_t *s)
{
  LIST_REMOVE(s, s_link);
  if(s->s_smb2 != NULL) {
    smb2_disconnect_share(s->s_smb2);
    smb2_destroy_context(s->s_smb2);
  }
  hts_mutex_destroy(&s->s_mutex);
  free(s->s_hostname);
  free(s->s_share);
  free(s);
}

/**
 * Periodically reap idle pooled metadata sessions.
 */
static void
smb2_pool_cleanup_cb(callout_t *c, void *opaque)
{
  int64_t now = arch_get_ts();
  smb2_session_t *s, *next;

  hts_mutex_lock(&smb2_pool_mutex);
  for(s = LIST_FIRST(&smb2_sessions); s != NULL; s = next) {
    next = LIST_NEXT(s, s_link);
    if(s->s_refcount == 0 && (s->s_broken || (now - s->s_last_used) > SMB2_POOL_IDLE_US))
      smb2_session_destroy_locked(s);
  }
  callout_arm(&smb2_cleanup_timer, smb2_pool_cleanup_cb, NULL,
              SMB2_CLEANUP_INTERVAL);
  hts_mutex_unlock(&smb2_pool_mutex);
}

/**
 * Acquire a pooled, mutex-locked SMB2 session for (hostname, port, target_share).
 */
static fa_err_code_t
smb2_pool_acquire(const smb2_parsed_url_t *pu, const char *target_share,
                  int fa_flags, smb2_session_t **out_sess,
                  char *errbuf, size_t errlen)
{
  char server_addr[192];
  smb2_session_t *s;
  struct smb2_context *smb2 = NULL;
  fa_err_code_t ferr;

  *out_sess = NULL;

  /* Fast-path lookup in existing pool. */
  hts_mutex_lock(&smb2_pool_mutex);
  LIST_FOREACH(s, &smb2_sessions, s_link) {
    if(!s->s_broken &&
       s->s_port == pu->port &&
       !strcmp(s->s_hostname, pu->hostname) &&
       !strcmp(s->s_share, target_share)) {
      s->s_refcount++;
      hts_mutex_unlock(&smb2_pool_mutex);

      hts_mutex_lock(&s->s_mutex);
      if(!s->s_broken && s->s_smb2 != NULL) {
        *out_sess = s;
        return FAP_OK;
      }

      /* Another thread marked the session broken while we waited on s_mutex. */
      hts_mutex_unlock(&s->s_mutex);
      hts_mutex_lock(&smb2_pool_mutex);
      s->s_refcount--;
      if(s->s_refcount == 0 && s->s_broken)
        smb2_session_destroy_locked(s);
      break;
    }
  }
  hts_mutex_unlock(&smb2_pool_mutex);

  if(smb2_resolve_server(pu->hostname, pu->port,
                         server_addr, sizeof(server_addr),
                         errbuf, errlen) < 0) {
    return FAP_ERROR;
  }

  ferr = smb2_connect_with_auth(pu, server_addr, target_share, fa_flags, NULL,
                                &smb2, errbuf, errlen);
  if(ferr != FAP_OK)
    return ferr;

  s = calloc(1, sizeof(smb2_session_t));
  if(s == NULL) {
    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Out of memory");
    return FAP_ERROR;
  }

  hts_mutex_init(&s->s_mutex);
  s->s_smb2 = smb2;
  s->s_hostname = strdup(pu->hostname);
  s->s_share = strdup(target_share);
  s->s_port = pu->port;
  s->s_refcount = 1;
  s->s_last_used = arch_get_ts();

  hts_mutex_lock(&smb2_pool_mutex);
  LIST_INSERT_HEAD(&smb2_sessions, s, s_link);
  hts_mutex_unlock(&smb2_pool_mutex);

  hts_mutex_lock(&s->s_mutex);
  *out_sess = s;
  return FAP_OK;
}

/**
 * Release a pooled SMB2 session, discarding it immediately if marked broken.
 */
static void
smb2_pool_release(smb2_session_t *s, int broken)
{
  if(s == NULL)
    return;

  if(broken)
    s->s_broken = 1;
  s->s_last_used = arch_get_ts();
  hts_mutex_unlock(&s->s_mutex);

  hts_mutex_lock(&smb2_pool_mutex);
  s->s_refcount--;
  if(s->s_refcount == 0 && s->s_broken)
    smb2_session_destroy_locked(s);
  hts_mutex_unlock(&smb2_pool_mutex);
}

/**
 * Enumerate visible DISKTREE shares on an smb://host root URL via IPC$/srvsvc.
 */
static int
smb2_enum_host_shares(const smb2_parsed_url_t *pu, fa_dir_t *fa,
                      int flags, char *errbuf, size_t errlen)
{
  smb2_session_t *sess = NULL;
  struct smb2_share_enum_reply *rep = NULL;
  int attempt;

  for(attempt = 0; attempt < 2; attempt++) {
    fa_err_code_t ferr = smb2_pool_acquire(pu, "IPC$", flags, &sess,
                                           errbuf, errlen);
    if(ferr != FAP_OK)
      return -1;

    rep = smb2_share_enum_sync(sess->s_smb2, SMB2_SHARE_INFO_1);
    if(rep != NULL)
      break;

    smb2_copy_err(sess->s_smb2, -EIO, errbuf, errlen);
    smb2_pool_release(sess, 1);
    sess = NULL;
  }

  if(rep == NULL)
    return -1;

  for(uint32_t i = 0; i < rep->entries_read; i++) {
    const struct smb2_share_info_1 *info = &rep->share_info.info_1[i];
    char entry_url[1024];

    if(info->netname == NULL)
      continue;

    /* Expose only non-hidden disk shares (exclude IPC$, ADMIN$, C$, PRINT$). */
    if(info->type != SMB2_SHARE_TYPE_DISKTREE)
      continue;

    snprintf(entry_url, sizeof(entry_url), "%s/%s", pu->base_url, info->netname);
    fa_dir_add(fa, entry_url, info->netname, CONTENT_SHARE);
  }

  smb2_free_data(sess->s_smb2, rep);
  smb2_pool_release(sess, 0);
  return 0;
}

/**
 * Scan either server shares (smb://host) or a share directory (smb://host/share[/dir]).
 */
static int
smb2_scandir(fa_protocol_t *fap, fa_dir_t *fa, const char *url,
             char *errbuf, size_t errlen, int flags)
{
  smb2_parsed_url_t pu;
  smb2_session_t *sess = NULL;
  struct smb2dir *dir = NULL;
  int attempt;

  if(smb2_parse_movian_url(url, &pu, errbuf, errlen) < 0)
    return -1;

  if(pu.share[0] == '\0')
    return smb2_enum_host_shares(&pu, fa, flags, errbuf, errlen);

  for(attempt = 0; attempt < 2; attempt++) {
    fa_err_code_t ferr = smb2_pool_acquire(&pu, pu.share, flags, &sess,
                                           errbuf, errlen);
    if(ferr != FAP_OK)
      return -1;

    dir = smb2_opendir(sess->s_smb2, pu.relpath);
    if(dir != NULL)
      break;

    smb2_copy_err(sess->s_smb2, -ENOENT, errbuf, errlen);
    /* Retry once on a fresh connection in case the pooled socket went stale. */
    smb2_pool_release(sess, 1);
    sess = NULL;
  }

  if(dir == NULL)
    return -1;

  const struct smb2dirent *ent;
  while((ent = smb2_readdir(sess->s_smb2, dir)) != NULL) {
    char entry_url[1024];
    int type;
    fa_dir_entry_t *fde;

    if(ent->name == NULL ||
       !strcmp(ent->name, ".") ||
       !strcmp(ent->name, ".."))
      continue;

    if(pu.relpath[0] != '\0') {
      snprintf(entry_url, sizeof(entry_url), "%s/%s/%s/%s",
               pu.base_url, pu.share, pu.relpath, ent->name);
    } else {
      snprintf(entry_url, sizeof(entry_url), "%s/%s/%s",
               pu.base_url, pu.share, ent->name);
    }

    type = (ent->st.smb2_type == SMB2_TYPE_DIRECTORY) ?
      CONTENT_DIR : CONTENT_FILE;

    fde = fa_dir_add(fa, entry_url, ent->name, type);
    if(fde != NULL) {
      fde->fde_stat.fs_size = (type == CONTENT_DIR) ?
        0 : (int64_t)ent->st.smb2_size;
      fde->fde_stat.fs_mtime = (time_t)ent->st.smb2_mtime;
      fde->fde_statdone = 1;
    }
  }

  smb2_closedir(sess->s_smb2, dir);
  smb2_pool_release(sess, 0);
  return 0;
}

/**
 * Open an SMB2 file using a dedicated context so concurrent reads never lock-contend.
 */
static fa_handle_t *
smb2_fa_open(fa_protocol_t *fap, const char *url, char *errbuf, size_t errlen,
             int flags, struct fa_open_extra *foe)
{
  smb2_parsed_url_t pu;
  char server_addr[192];
  struct smb2_context *smb2 = NULL;
  struct smb2fh *fh = NULL;
  struct smb2_stat_64 st;
  smb2_file_t *sf;
  cancellable_t *c = (foe != NULL) ? foe->foe_cancellable : NULL;
  int is_bg = !!(flags & FA_NON_INTERACTIVE);
  fa_err_code_t ferr;
  int oflags;
  uint32_t max_rw;

  if(cancellable_is_cancelled(c)) {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Cancelled");
    return NULL;
  }

  if(smb2_parse_movian_url(url, &pu, errbuf, errlen) < 0)
    return NULL;

  if(pu.share[0] == '\0' || pu.relpath[0] == '\0') {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Invalid URL for operation");
    return NULL;
  }

  if(is_bg && smb2_bg_acquire(c) < 0) {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Cancelled");
    return NULL;
  }

  if(smb2_resolve_server(pu.hostname, pu.port,
                         server_addr, sizeof(server_addr),
                         errbuf, errlen) < 0) {
    if(is_bg)
      smb2_bg_release();
    return NULL;
  }

  ferr = smb2_connect_with_auth(&pu, server_addr, pu.share, flags, c,
                                &smb2, errbuf, errlen);
  if(ferr != FAP_OK) {
    if(is_bg)
      smb2_bg_release();
    return NULL;
  }

  if(cancellable_is_cancelled(c)) {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Cancelled");
    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);
    if(is_bg)
      smb2_bg_release();
    return NULL;
  }

  if(flags & FA_WRITE) {
    oflags = O_WRONLY | O_CREAT;
  } else {
    oflags = O_RDONLY;
  }

  fh = smb2_open(smb2, pu.relpath, oflags);
  if(fh == NULL) {
    smb2_copy_err(smb2, -ENOENT, errbuf, errlen);
    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);
    if(is_bg)
      smb2_bg_release();
    return NULL;
  }

  if((flags & FA_WRITE) && !(flags & FA_APPEND)) {
    if(smb2_ftruncate(smb2, fh, 0) < 0) {
      smb2_copy_err(smb2, -EIO, errbuf, errlen);
      smb2_close(smb2, fh);
      smb2_disconnect_share(smb2);
      smb2_destroy_context(smb2);
      if(is_bg)
        smb2_bg_release();
      return NULL;
    }
  }

  memset(&st, 0, sizeof(st));
  if(smb2_fstat(smb2, fh, &st) < 0) {
    smb2_copy_err(smb2, -EIO, errbuf, errlen);
    smb2_close(smb2, fh);
    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);
    if(is_bg)
      smb2_bg_release();
    return NULL;
  }

  sf = calloc(1, sizeof(smb2_file_t));
  if(sf == NULL) {
    smb2_close(smb2, fh);
    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);
    if(is_bg)
      smb2_bg_release();
    return NULL;
  }

  sf->h.fh_proto = fap;
  sf->sf_smb2 = smb2;
  sf->sf_fh = fh;
  sf->sf_cancellable = (c != NULL) ? cancellable_retain(c) : NULL;
  sf->sf_is_bg = is_bg;
  sf->sf_file_size = st.smb2_size;
  sf->sf_pos = (flags & (FA_WRITE | FA_APPEND)) == (FA_WRITE | FA_APPEND) ?
    st.smb2_size : 0;

  max_rw = smb2_get_max_read_size(smb2);
  if(max_rw < SMB2_MIN_CHUNK_SIZE)
    max_rw = SMB2_MIN_CHUNK_SIZE;
  else if(max_rw > SMB2_MAX_CHUNK_SIZE)
    max_rw = SMB2_MAX_CHUNK_SIZE;
  sf->sf_max_read = max_rw;

  max_rw = smb2_get_max_write_size(smb2);
  if(max_rw < SMB2_MIN_CHUNK_SIZE)
    max_rw = SMB2_MIN_CHUNK_SIZE;
  else if(max_rw > SMB2_MAX_CHUNK_SIZE)
    max_rw = SMB2_MAX_CHUNK_SIZE;
  sf->sf_max_write = max_rw;

  return &sf->h;
}

/**
 * Completion callback for cancellable async SMB2 read/close requests.
 */
static void
smb2_async_op_cb(struct smb2_context *smb2, int status,
                 void *command_data, void *private_data)
{
  smb2_async_op_state_t *st = private_data;
  (void)smb2;
  (void)command_data;

  if(st == NULL)
    return;

  if(st->aborted) {
    free(st);
    return;
  }

  st->status = status;
  st->done = 1;
}

/**
 * Poll a libsmb2 context in short intervals while honoring cancellable_t.
 * Prevents GLW UI teardown joins from hanging inside libsmb2's sync poll loop.
 */
static int
smb2_wait_cancellable(smb2_file_t *sf, smb2_async_op_state_t *st)
{
  while(!st->done) {
    if(cancellable_is_cancelled(sf->sf_cancellable)) {
      st->aborted = 1;
      sf->sf_broken = 1;
      return -1;
    }

    struct pollfd pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.fd = smb2_get_fd(sf->sf_smb2);
    pfd.events = smb2_which_events(sf->sf_smb2);

    if(pfd.fd < 0) {
      usleep(50 * 1000);
      if(smb2_service(sf->sf_smb2, 0) < 0) {
        st->aborted = 1;
        sf->sf_broken = 1;
        return -1;
      }
      continue;
    }

    int pr = poll(&pfd, 1, 100);
    if(pr < 0) {
      if(errno == EINTR)
        continue;
      st->aborted = 1;
      sf->sf_broken = 1;
      return -1;
    }

    if(smb2_service(sf->sf_smb2, pfd.revents) < 0) {
      st->aborted = 1;
      sf->sf_broken = 1;
      return -1;
    }
  }

  int status = st->status;
  free(st);
  if(status < 0)
    sf->sf_broken = 1;
  return status;
}

/**
 * Close an open SMB2 file handle and release its dedicated context.
 */
static void
smb2_fa_close(fa_handle_t *fh)
{
  smb2_file_t *sf = (smb2_file_t *)fh;
  int is_bg;
  int skip_net_close;

  if(sf == NULL)
    return;

  is_bg = sf->sf_is_bg;
  skip_net_close = sf->sf_broken || cancellable_is_cancelled(sf->sf_cancellable);

  if(sf->sf_smb2 != NULL) {
    if(sf->sf_fh != NULL) {
      if(skip_net_close) {
        /* Queue async close so smb2_destroy_context() frees smb2fh without blocking I/O. */
        (void)smb2_close_async(sf->sf_smb2, sf->sf_fh, smb2_async_op_cb, NULL);
      } else {
        smb2_async_op_state_t *st = calloc(1, sizeof(*st));
        if(st != NULL &&
           smb2_close_async(sf->sf_smb2, sf->sf_fh, smb2_async_op_cb, st) == 0) {
          (void)smb2_wait_cancellable(sf, st);
        } else {
          free(st);
          smb2_close(sf->sf_smb2, sf->sf_fh);
        }
      }
    }
    if(!sf->sf_broken && !cancellable_is_cancelled(sf->sf_cancellable))
      smb2_disconnect_share(sf->sf_smb2);
    smb2_destroy_context(sf->sf_smb2);
  }
  cancellable_release(sf->sf_cancellable);
  free(sf);

  if(is_bg)
    smb2_bg_release();
}

/**
 * Read up to size bytes starting at sf_pos, chunked by negotiated max_read_size.
 */
static int
smb2_fa_read(fa_handle_t *fh, void *buf, size_t size)
{
  smb2_file_t *sf = (smb2_file_t *)fh;
  size_t total = 0;

  if(sf->sf_broken || cancellable_is_cancelled(sf->sf_cancellable))
    return -1;

  if(sf->sf_pos >= sf->sf_file_size || size == 0)
    return 0;

  if(size > sf->sf_file_size - sf->sf_pos)
    size = (size_t)(sf->sf_file_size - sf->sf_pos);

  while(total < size) {
    size_t remain = size - total;
    uint32_t chunk = (uint32_t)MIN(remain, (size_t)sf->sf_max_read);
    smb2_async_op_state_t *st;
    int n;

    if(sf->sf_broken || cancellable_is_cancelled(sf->sf_cancellable))
      return (total > 0) ? (int)total : -1;

    st = calloc(1, sizeof(*st));
    if(st == NULL)
      return (total > 0) ? (int)total : -1;

    if(smb2_pread_async(sf->sf_smb2, sf->sf_fh,
                        (uint8_t *)buf + total, chunk, sf->sf_pos,
                        smb2_async_op_cb, st) < 0) {
      free(st);
      sf->sf_broken = 1;
      return (total > 0) ? (int)total : -1;
    }

    n = smb2_wait_cancellable(sf, st);
    if(n < 0)
      return (total > 0) ? (int)total : -1;
    if(n == 0)
      break;

    sf->sf_pos += (uint64_t)n;
    total += (size_t)n;
    if((uint32_t)n < chunk)
      break;
  }

  return (int)total;
}

/**
 * Write size bytes starting at sf_pos, chunked by negotiated max_write_size.
 */
static int
smb2_fa_write(fa_handle_t *fh, const void *buf, size_t size)
{
  smb2_file_t *sf = (smb2_file_t *)fh;
  size_t total = 0;

  while(total < size) {
    size_t remain = size - total;
    uint32_t chunk = (uint32_t)MIN(remain, (size_t)sf->sf_max_write);
    int n = smb2_pwrite(sf->sf_smb2, sf->sf_fh,
                        (const uint8_t *)buf + total, chunk, sf->sf_pos);
    if(n <= 0)
      return (total > 0) ? (int)total : -1;

    sf->sf_pos += (uint64_t)n;
    total += (size_t)n;
    if(sf->sf_pos > sf->sf_file_size)
      sf->sf_file_size = sf->sf_pos;
  }

  return (int)total;
}

/**
 * Seek within an open SMB2 file.
 */
static int64_t
smb2_fa_seek(fa_handle_t *fh, int64_t pos, int whence, int lazy)
{
  smb2_file_t *sf = (smb2_file_t *)fh;
  int64_t np;

  switch(whence) {
  case SEEK_SET:
    np = pos;
    break;
  case SEEK_CUR:
    np = (int64_t)sf->sf_pos + pos;
    break;
  case SEEK_END:
    np = (int64_t)sf->sf_file_size + pos;
    break;
  default:
    return -1;
  }

  if(np < 0)
    return -1;

  sf->sf_pos = (uint64_t)np;
  return np;
}

/**
 * Return cached file size of an open SMB2 file handle.
 */
static int64_t
smb2_fa_fsize(fa_handle_t *fh)
{
  smb2_file_t *sf = (smb2_file_t *)fh;
  return (int64_t)sf->sf_file_size;
}

/**
 * Truncate an open SMB2 file handle.
 */
static fa_err_code_t
smb2_fa_ftruncate(fa_handle_t *fh, uint64_t newsize)
{
  smb2_file_t *sf = (smb2_file_t *)fh;
  int rc = smb2_ftruncate(sf->sf_smb2, sf->sf_fh, newsize);
  if(rc < 0)
    return smb2_map_err(sf->sf_smb2, rc);

  sf->sf_file_size = newsize;
  if(sf->sf_pos > newsize)
    sf->sf_pos = newsize;
  return FAP_OK;
}

/**
 * Stat an SMB2 server root, share root, directory, or file.
 */
static int
smb2_fa_stat(fa_protocol_t *fap, const char *url, struct fa_stat *fs,
             int flags, char *errbuf, size_t errlen)
{
  smb2_parsed_url_t pu;
  smb2_session_t *sess = NULL;
  struct smb2_stat_64 st;
  int attempt;
  int rc = -1;

  if(smb2_parse_movian_url(url, &pu, errbuf, errlen) < 0)
    return FAP_ERROR;

  if(pu.share[0] == '\0') {
    fa_err_code_t ferr = smb2_pool_acquire(&pu, "IPC$", flags, &sess,
                                           errbuf, errlen);
    if(ferr == FAP_NEED_AUTH)
      return FAP_NEED_AUTH;
    if(ferr != FAP_OK)
      return FAP_ERROR;
    smb2_pool_release(sess, 0);

    memset(fs, 0, sizeof(*fs));
    fs->fs_type = CONTENT_SHARE;
    return FAP_OK;
  }

  for(attempt = 0; attempt < 2; attempt++) {
    fa_err_code_t ferr = smb2_pool_acquire(&pu, pu.share, flags, &sess,
                                           errbuf, errlen);
    if(ferr == FAP_NEED_AUTH)
      return FAP_NEED_AUTH;
    if(ferr != FAP_OK)
      return FAP_ERROR;

    memset(&st, 0, sizeof(st));
    rc = smb2_stat(sess->s_smb2, pu.relpath, &st);
    if(rc == 0) {
      smb2_pool_release(sess, 0);
      memset(fs, 0, sizeof(*fs));
      fs->fs_type = (st.smb2_type == SMB2_TYPE_DIRECTORY) ?
        CONTENT_DIR : CONTENT_FILE;
      fs->fs_size = (fs->fs_type == CONTENT_DIR) ? 0 : (int64_t)st.smb2_size;
      fs->fs_mtime = (time_t)st.smb2_mtime;
      return FAP_OK;
    }

    int broken = smb2_is_transport_error(rc);
    smb2_copy_err(sess->s_smb2, rc, errbuf, errlen);
    smb2_pool_release(sess, broken);
    sess = NULL;
    if(!broken)
      break;
  }

  return FAP_ERROR;
}

/**
 * Helper for single-path metadata mutations (unlink, rmdir, mkdir).
 */
typedef enum {
  SMB2_OP_UNLINK,
  SMB2_OP_RMDIR,
  SMB2_OP_MKDIR,
} smb2_path_op_t;

static int
smb2_do_path_op(const char *url, smb2_path_op_t op,
                char *errbuf, size_t errlen, fa_err_code_t *out_ferr)
{
  smb2_parsed_url_t pu;
  smb2_session_t *sess = NULL;
  int attempt;
  int rc = -EINVAL;

  if(out_ferr != NULL)
    *out_ferr = FAP_ERROR;

  if(smb2_parse_movian_url(url, &pu, errbuf, errlen) < 0)
    return -1;

  if(pu.share[0] == '\0' || pu.relpath[0] == '\0') {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Invalid URL for operation");
    return -1;
  }

  for(attempt = 0; attempt < 2; attempt++) {
    fa_err_code_t ferr = smb2_pool_acquire(&pu, pu.share, 0, &sess,
                                           errbuf, errlen);
    if(ferr != FAP_OK) {
      if(out_ferr != NULL)
        *out_ferr = ferr;
      return -1;
    }

    switch(op) {
    case SMB2_OP_UNLINK:
      rc = smb2_unlink(sess->s_smb2, pu.relpath);
      break;
    case SMB2_OP_RMDIR:
      rc = smb2_rmdir(sess->s_smb2, pu.relpath);
      break;
    case SMB2_OP_MKDIR:
      rc = smb2_mkdir(sess->s_smb2, pu.relpath);
      break;
    }

    if(rc == 0) {
      smb2_pool_release(sess, 0);
      if(out_ferr != NULL)
        *out_ferr = FAP_OK;
      return 0;
    }

    int broken = smb2_is_transport_error(rc);
    if(out_ferr != NULL)
      *out_ferr = smb2_map_err(sess->s_smb2, rc);
    smb2_copy_err(sess->s_smb2, rc, errbuf, errlen);
    smb2_pool_release(sess, broken);
    sess = NULL;
    if(!broken)
      break;
  }

  return -1;
}

/**
 * Delete a file on an SMB2 share.
 */
static int
smb2_fa_unlink(const fa_protocol_t *fap, const char *url,
               char *errbuf, size_t errlen)
{
  return smb2_do_path_op(url, SMB2_OP_UNLINK, errbuf, errlen, NULL);
}

/**
 * Delete an empty directory on an SMB2 share.
 */
static int
smb2_fa_rmdir(const fa_protocol_t *fap, const char *url,
              char *errbuf, size_t errlen)
{
  return smb2_do_path_op(url, SMB2_OP_RMDIR, errbuf, errlen, NULL);
}

/**
 * Create a directory on an SMB2 share.
 */
static fa_err_code_t
smb2_fa_makedir(fa_protocol_t *fap, const char *url)
{
  fa_err_code_t ferr = FAP_ERROR;
  smb2_do_path_op(url, SMB2_OP_MKDIR, NULL, 0, &ferr);
  return ferr;
}

/**
 * Rename a file or directory within the same SMB2 share (-2 if cross-share/host).
 */
static int
smb2_fa_rename(const fa_protocol_t *fap, const char *old_url,
               const char *new_url, char *errbuf, size_t errlen)
{
  smb2_parsed_url_t old_pu, new_pu;
  smb2_session_t *sess = NULL;
  int attempt;
  int rc = -EINVAL;

  if(smb2_parse_movian_url(old_url, &old_pu, errbuf, errlen) < 0 ||
     smb2_parse_movian_url(new_url, &new_pu, errbuf, errlen) < 0) {
    return -1;
  }

  if(old_pu.port != new_pu.port ||
     strcmp(old_pu.hostname, new_pu.hostname) != 0 ||
     strcmp(old_pu.share, new_pu.share) != 0) {
    return -2;
  }

  if(old_pu.share[0] == '\0' || old_pu.relpath[0] == '\0' ||
     new_pu.relpath[0] == '\0') {
    if(errbuf != NULL && errlen > 0)
      snprintf(errbuf, errlen, "Invalid URL for rename");
    return -1;
  }

  for(attempt = 0; attempt < 2; attempt++) {
    fa_err_code_t ferr = smb2_pool_acquire(&old_pu, old_pu.share, 0, &sess,
                                           errbuf, errlen);
    if(ferr != FAP_OK)
      return -1;

    rc = smb2_rename(sess->s_smb2, old_pu.relpath, new_pu.relpath);
    if(rc == 0) {
      smb2_pool_release(sess, 0);
      return 0;
    }

    int broken = smb2_is_transport_error(rc);
    smb2_copy_err(sess->s_smb2, rc, errbuf, errlen);
    smb2_pool_release(sess, broken);
    sess = NULL;
    if(!broken)
      break;
  }

  return -1;
}

/**
 * Disallow parking SMB2 file handles in fa_buffer to avoid stale server locks.
 */
static int
smb2_no_parking(fa_handle_t *fh)
{
  return 1;
}

/**
 * Initialize global SMB2 session pool and periodic idle reaper.
 */
static void
smb2_proto_init(void)
{
  hts_mutex_init(&smb2_pool_mutex);
  hts_mutex_init(&smb2_bg_mutex);
  hts_cond_init(&smb2_bg_cond, &smb2_bg_mutex);
  smb2_bg_open_count = 0;
  LIST_INIT(&smb2_sessions);
  callout_arm(&smb2_cleanup_timer, smb2_pool_cleanup_cb, NULL,
              SMB2_CLEANUP_INTERVAL);
}

/**
 * Main SMB protocol dispatch backed by libsmb2 (SMB 2.02 / 2.1 / 3.x).
 */
static fa_protocol_t fa_protocol_smb = {
  .fap_flags      = FAP_INCLUDE_PROTO_IN_URL | FAP_ALLOW_CACHE,
  .fap_init       = smb2_proto_init,
  .fap_name       = "smb",
  .fap_scan       = smb2_scandir,
  .fap_open       = smb2_fa_open,
  .fap_close      = smb2_fa_close,
  .fap_read       = smb2_fa_read,
  .fap_write      = smb2_fa_write,
  .fap_seek       = smb2_fa_seek,
  .fap_fsize      = smb2_fa_fsize,
  .fap_ftruncate  = smb2_fa_ftruncate,
  .fap_stat       = smb2_fa_stat,
  .fap_unlink     = smb2_fa_unlink,
  .fap_rmdir      = smb2_fa_rmdir,
  .fap_makedir    = smb2_fa_makedir,
  .fap_rename     = smb2_fa_rename,
  .fap_no_parking = smb2_no_parking,
};
FAP_REGISTER(smb);
