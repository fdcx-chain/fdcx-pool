/*
 * Copyright 2014-2017,2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 */

#include "config.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <string.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include "fdcxpool.h"
#include "libfdcxpool.h"
#include "uthash.h"
#include "utlist.h"
#include "stratifier.h"
#include "generator.h"

#define MAX_MSGSIZE 1024

typedef struct client_instance client_instance_t;
typedef struct sender_send sender_send_t;

struct client_instance {
	/* For clients hashtable */
	UT_hash_handle hh;
	int64_t id;

	/* fd cannot be changed while a ref is held */
	int fd;

	/* Reference count for when this instance is used outside of the
	 * connector_data lock */
	int ref;

	/* Have we disabled this client to be removed when there are no refs? */
	bool invalid;

	/* For dead_clients list */
	client_instance_t *dead_next;
	client_instance_t *dead_prev;

	client_instance_t *recycled_next;
	client_instance_t *recycled_prev;


	struct sockaddr_storage address_storage;
	struct sockaddr *address;
	char address_name[INET6_ADDRSTRLEN];

	/* Which serverurl is this instance connected to */
	int server;

	char *buf;
	unsigned long bufofs;

	/* Are we currently sending a blocked message from this client */
	sender_send_t *sending;

	/* Time this client started blocking, 0 when not blocked */
	time_t blocked_time;

	/* Time this client was accepted, and whether it has ever delivered a
	 * complete message. A stratum_instance_t is only created once a whole
	 * message reaches the stratifier, so a socket that connects and stays
	 * silent is invisible to the stratifier's unauthorised client reaper
	 * while still occupying an fd and a maxclients slot. Only the connector
	 * can see these, so they are reaped here. got_msg is the SV1 latch
	 * (first complete JSON); SV2 uses the setup/channel fields below. */
	time_t accept_time;
	bool got_msg;

	/* The size of the socket send buffer */
	int sendbufsize;

	/* Bytes currently queued but not yet written to this client. Only
	 * modified under the owning csender's lock. */
	int64_t queued_bytes;

	/* TLS session of a client of a tlsurl server, NULL on plain servers.
	 * The event worker reads and the sender writes, tls_lock keeps them
	 * apart. Freed only when the client is recycled, so a holder of a
	 * reference can always use it. */
	SSL *ssl;
	mutex_t tls_lock;
	/* The session needs the socket writable to go on (handshake) */
	bool tls_want_write;
	/* Version and cipher of the finished handshake are logged */
	bool tls_logged;
};

struct sender_send {
	struct sender_send *next;
	struct sender_send *prev;

	client_instance_t *client;
	char *buf;
	int len;
	int ofs;
	/* Length accounted against the client's queued_bytes at queue time.
	 * len is consumed by partial writes and rewritten by SV2 encryption so
	 * it cannot be used to reverse the accounting. */
	int qlen;
};

typedef struct csender csender_t;

/* Private data for the connector */
struct connector_data {
	cklock_t lock;
	proc_instance_t *pi;

	time_t start_time;

	/* Array of server fds */
	int *serverfd;
	/* All time count of clients connected */
	int nfds;
	/* The epoll fd */
	int epfd;

	bool accept;
	pthread_t pth_receiver;

	/* For the hashtable of all clients */
	client_instance_t *clients;
	/* Linked list of dead clients no longer in use but may still have references */
	client_instance_t *dead_clients;
	/* Linked list of client structures we can reuse */
	client_instance_t *recycled_clients;

	int clients_generated;
	int dead_generated;

	int64_t client_ids;

	/* client yyjson message process queue */
	ckmsgq_t *cympq;

	/* client message event process queue */
	ckmsgq_t *cevents;

	/* Array of nsenders independent sender shards. Each shard is its own
	 * thread with its own pending-send queue, handling the disjoint set of
	 * clients whose id modulo nsenders equals the shard index, so per-client
	 * send state needs no locking. */
	int nsenders;
	csender_t *csenders;

	/* Have we given the warning about inability to raise sendbuf size */
	bool wmem_warn;

	/* TLS context of new clients of tlsurl servers, NULL without them.
	 * Only the receiver thread makes sessions and swaps it; a session
	 * keeps its own reference, so the old one goes when its last client
	 * does. The times are of the files it was loaded from. */
	SSL_CTX *tls_ctx;
	time_t tls_certtime;
	time_t tls_keytime;
	time_t tls_checked;
};

typedef struct connector_data cdata_t;

/* One shard of the sender: an independent thread with its own pending-send
 * queue and lock/cond, handling clients whose id modulo cdata->nsenders equals
 * this shard's index. */
struct csender {
	cdata_t *cdata;
	int id;

	/* Linked list of pending sends for this shard */
	sender_send_t *sends;

	int64_t sends_generated;
	int64_t sends_delayed;
	int64_t sends_queued;
	int64_t sends_size;

	mutex_t lock;
	pthread_cond_t cond;
	pthread_t pth;
};


/* Increase the reference count of instance */
static void __inc_instance_ref(client_instance_t *client)
{
	client->ref++;
}

/* Increase the reference count of instance */
static void __dec_instance_ref(client_instance_t *client)
{
	client->ref--;
}

static void dec_instance_ref(cdata_t *cdata, client_instance_t *client)
{
	ck_wlock(&cdata->lock);
	__dec_instance_ref(client);
	ck_wunlock(&cdata->lock);
}

/* Recruit a client structure from a recycled one if available, creating a
 * new structure only if we have none to reuse. */
static client_instance_t *recruit_client(cdata_t *cdata)
{
	client_instance_t *client = NULL;

	ck_wlock(&cdata->lock);
	if (cdata->recycled_clients) {
		client = cdata->recycled_clients;
		DL_DELETE2(cdata->recycled_clients, client, recycled_prev, recycled_next);
	} else
		cdata->clients_generated++;
	ck_wunlock(&cdata->lock);

	if (!client) {
		LOGDEBUG("Connector created new client instance");
		client = ckzalloc(sizeof(client_instance_t));
	} else
		LOGDEBUG("Connector recycled client instance");

	client->buf = ckzalloc(PAGESIZE);

	return client;
}

static void __recycle_client(cdata_t *cdata, client_instance_t *client)
{
	/* No reference is left, so neither thread uses the session */
	if (client->ssl) {
		SSL_free(client->ssl);
		mutex_destroy(&client->tls_lock);
	}
	dealloc(client->buf);
	memset(client, 0, sizeof(client_instance_t));
	client->id = -1;
	DL_APPEND2(cdata->recycled_clients, client, recycled_prev, recycled_next);
}

static void recycle_client(cdata_t *cdata, client_instance_t *client)
{
	ck_wlock(&cdata->lock);
	__recycle_client(cdata, client);
	ck_wunlock(&cdata->lock);
}

/* Allocate a unique local client id for the stratifier. */
int64_t connector_newclientid(void)
{
	int64_t ret;

	cdata_t *cdata = fdcxpool.cdata;

	ck_wlock(&cdata->lock);
	ret = cdata->client_ids++;
	ck_wunlock(&cdata->lock);

	return ret;
}

/* Last OpenSSL error of this thread as text, for the log */
static const char *tls_error_text(char *buf, const size_t len)
{
	unsigned long err = ERR_get_error();

	if (!err)
		return "no reason given";
	ERR_error_string_n(err, buf, len);
	ERR_clear_error();
	return buf;
}

/* Modification time of a file, 0 when it can not be read */
static time_t file_mtime(const char *path)
{
	struct stat st;

	if (stat(path, &st))
		return 0;
	return st.st_mtime;
}

/* Context of the TLS servers from tlscert and tlskey: TLS 1.3 only, no
 * session resumption (miners keep one connection), partial writes like the
 * plain sockets. NULL with a logged reason when the files do not fit. */
static SSL_CTX *tls_load_ctx(void)
{
	char err[256];
	SSL_CTX *ctx;

	ERR_clear_error();
	ctx = SSL_CTX_new(TLS_server_method());
	if (unlikely(!ctx)) {
		LOGWARNING("TLS context could not be made: %s", tls_error_text(err, sizeof(err)));
		return NULL;
	}
	SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
	SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER |
			 SSL_MODE_RELEASE_BUFFERS);
	SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
	SSL_CTX_set_num_tickets(ctx, 0);
	if (SSL_CTX_use_certificate_chain_file(ctx, fdcxpool.tlscert) != 1) {
		LOGWARNING("TLS certificate %s could not be loaded: %s", fdcxpool.tlscert,
			   tls_error_text(err, sizeof(err)));
		goto fail;
	}
	if (SSL_CTX_use_PrivateKey_file(ctx, fdcxpool.tlskey, SSL_FILETYPE_PEM) != 1) {
		LOGWARNING("TLS key %s could not be loaded: %s", fdcxpool.tlskey,
			   tls_error_text(err, sizeof(err)));
		goto fail;
	}
	if (SSL_CTX_check_private_key(ctx) != 1) {
		LOGWARNING("TLS key %s does not fit certificate %s: %s", fdcxpool.tlskey,
			   fdcxpool.tlscert, tls_error_text(err, sizeof(err)));
		goto fail;
	}
	return ctx;
fail:
	SSL_CTX_free(ctx);
	return NULL;
}

/* Seconds between looks at the certificate files */
#define TLS_RELOAD_CHECK 60

/* Receiver thread, once a second: a renewed certificate or key is used for
 * new clients, connected ones keep the session they have. A pair that does
 * not load yet (one file copied, the other not) is tried again next time. */
static void tls_check_reload(cdata_t *cdata, const time_t now_t)
{
	time_t certtime, keytime;
	SSL_CTX *ctx;

	if (!cdata->tls_ctx || now_t - cdata->tls_checked < TLS_RELOAD_CHECK)
		return;
	cdata->tls_checked = now_t;
	certtime = file_mtime(fdcxpool.tlscert);
	keytime = file_mtime(fdcxpool.tlskey);
	if (certtime == cdata->tls_certtime && keytime == cdata->tls_keytime)
		return;
	ctx = tls_load_ctx();
	if (!ctx) {
		LOGWARNING("TLS certificate files changed but do not load, new clients keep the old one");
		return;
	}
	SSL_CTX_free(cdata->tls_ctx);
	cdata->tls_ctx = ctx;
	cdata->tls_certtime = certtime;
	cdata->tls_keytime = keytime;
	LOGWARNING("TLS certificate %s loaded again for new clients", fdcxpool.tlscert);
}

/* Server side TLS session on a new socket, the handshake runs with the reads */
static SSL *tls_new_session(cdata_t *cdata, const int fd)
{
	char err[256];
	SSL *ssl;

	ERR_clear_error();
	ssl = SSL_new(cdata->tls_ctx);
	if (unlikely(!ssl)) {
		LOGWARNING("TLS session could not be made: %s", tls_error_text(err, sizeof(err)));
		return NULL;
	}
	if (unlikely(SSL_set_fd(ssl, fd) != 1)) {
		LOGWARNING("TLS session could not take socket %d: %s", fd, tls_error_text(err, sizeof(err)));
		SSL_free(ssl);
		return NULL;
	}
	SSL_set_accept_state(ssl);
	return ssl;
}

/* Decrypted bytes of a TLS client like read(): count, 0 when nothing more
 * can be read now, -1 when the session closed or failed, logged here. Runs
 * the handshake too, which may need the socket writable (tls_want_write). */
static int tls_read(client_instance_t *client, char *buf, const int len)
{
	char err[256];
	int ret, sslerr;

	mutex_lock(&client->tls_lock);
	ERR_clear_error();
	errno = 0;
	ret = SSL_read(client->ssl, buf, len);
	sslerr = ret > 0 ? SSL_ERROR_NONE : SSL_get_error(client->ssl, ret);
	client->tls_want_write = sslerr == SSL_ERROR_WANT_WRITE;
	if (ret > 0 && unlikely(!client->tls_logged)) {
		client->tls_logged = true;
		LOGINFO("Client id %"PRId64" %s speaks %s with %s", client->id, client->address_name,
			SSL_get_version(client->ssl), SSL_get_cipher_name(client->ssl));
	}
	switch (sslerr) {
		case SSL_ERROR_NONE:
			break;
		case SSL_ERROR_WANT_READ:
		case SSL_ERROR_WANT_WRITE:
			ret = 0;
			break;
		case SSL_ERROR_ZERO_RETURN:
			LOGINFO("Client id %"PRId64" fd %d closed its TLS session", client->id, client->fd);
			ret = -1;
			break;
		case SSL_ERROR_SYSCALL:
			LOGINFO("Client id %"PRId64" fd %d disconnected during TLS read errno %d %s",
				client->id, client->fd, errno, errno ? strerror(errno) : "");
			ret = -1;
			break;
		default:
			/* A plain stratum client on a TLS port lands here too */
			LOGINFO("Client id %"PRId64" fd %d %s TLS failed: %s", client->id, client->fd,
				client->address_name, tls_error_text(err, sizeof(err)));
			ret = -1;
			break;
	}
	mutex_unlock(&client->tls_lock);
	return ret;
}

/* Encrypted write of a TLS client like write(): count, 0 when the socket or
 * the handshake can take nothing now, -1 with errno set when the session
 * failed. */
static int tls_write(client_instance_t *client, const char *buf, const int len)
{
	char err[256];
	int ret, sslerr;

	mutex_lock(&client->tls_lock);
	ERR_clear_error();
	errno = 0;
	ret = SSL_write(client->ssl, buf, len);
	sslerr = ret > 0 ? SSL_ERROR_NONE : SSL_get_error(client->ssl, ret);
	switch (sslerr) {
		case SSL_ERROR_NONE:
			break;
		case SSL_ERROR_WANT_READ:
		case SSL_ERROR_WANT_WRITE:
			ret = 0;
			break;
		case SSL_ERROR_SYSCALL:
			if (!errno)
				errno = ECONNRESET;
			ret = -1;
			break;
		default:
			LOGINFO("Client id %"PRId64" fd %d TLS write failed: %s", client->id, client->fd,
				tls_error_text(err, sizeof(err)));
			errno = EPROTO;
			ret = -1;
			break;
	}
	mutex_unlock(&client->tls_lock);
	return ret;
}

/* Accepts incoming connections on the server socket and generates client
 * instances */
static int accept_client(cdata_t *cdata, const int epfd, const uint64_t server)
{
	int fd, port, no_clients, sockd;
	client_instance_t *client;
	struct epoll_event event;
	socklen_t address_len;
	socklen_t optlen;

	ck_rlock(&cdata->lock);
	no_clients = HASH_COUNT(cdata->clients);
	ck_runlock(&cdata->lock);

	sockd = cdata->serverfd[server];

	if (unlikely(fdcxpool.maxclients && no_clients >= fdcxpool.maxclients)) {
		static time_t last_full_warn = 0;
		static int full_suppressed = 0;
		time_t now_t = time(NULL);

		/* The listen socket is level triggered so leaving the pending
		 * connection unaccepted makes epoll_wait return immediately
		 * forever, spinning a core and flooding the log. Accept and
		 * close it instead so the backlog drains, and rate limit the
		 * warning. */
		fd = accept(sockd, NULL, NULL);
		if (likely(fd >= 0))
			Close(fd);
		if (now_t - last_full_warn >= 60) {
			if (full_suppressed) {
				LOGWARNING("Server full with %d clients (%d further connections dropped)",
					   no_clients, full_suppressed);
			} else
				LOGWARNING("Server full with %d clients", no_clients);
			last_full_warn = now_t;
			full_suppressed = 0;
		} else
			full_suppressed++;
		return 0;
	}

	client = recruit_client(cdata);
	client->server = server;
	client->address = (struct sockaddr *)&client->address_storage;
	address_len = sizeof(client->address_storage);
	fd = accept(sockd, client->address, &address_len);
	if (unlikely(fd < 0)) {
		/* Handle these errors gracefully should we ever share this
		 * socket */
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) {
			LOGNOTICE("Recoverable error on accept in accept_client");
			recycle_client(cdata, client);
			return 0;
		}
		LOGERR("Failed to accept on socket %d in acceptor", sockd);
		recycle_client(cdata, client);
		return -1;
	}

	switch (client->address->sa_family) {
		const struct sockaddr_in *inet4_in;
		const struct sockaddr_in6 *inet6_in;

		case AF_INET:
			inet4_in = (struct sockaddr_in *)client->address;
			inet_ntop(AF_INET, &inet4_in->sin_addr, client->address_name, INET6_ADDRSTRLEN);
			port = htons(inet4_in->sin_port);
			break;
		case AF_INET6:
			inet6_in = (struct sockaddr_in6 *)client->address;
			inet_ntop(AF_INET6, &inet6_in->sin6_addr, client->address_name, INET6_ADDRSTRLEN);
			port = htons(inet6_in->sin6_port);
			break;
		default:
			LOGWARNING("Unknown INET type for client %d on socket %d",
				   cdata->nfds, fd);
			Close(fd);
			recycle_client(cdata, client);
			return 0;
	}

	keep_sockalive(fd);
	noblock_socket(fd);

	if (fdcxpool.server_tls && fdcxpool.server_tls[server]) {
		client->ssl = tls_new_session(cdata, fd);
		if (unlikely(!client->ssl)) {
			Close(fd);
			recycle_client(cdata, client);
			return 0;
		}
		mutex_init(&client->tls_lock);
	}

	LOGINFO("Connected new client %d on socket %d to %d active clients from %s:%d%s",
		cdata->nfds, fd, no_clients, client->address_name, port, client->ssl ? " (TLS)" : "");


	ck_wlock(&cdata->lock);
	client->id = cdata->client_ids++;
	HASH_ADD_I64(cdata->clients, id, client);
	cdata->nfds++;
	ck_wunlock(&cdata->lock);


	/* We increase the ref count on this client as epoll creates a pointer
	 * to it. We drop that reference when the socket is closed which
	 * removes it automatically from the epoll list. */
	__inc_instance_ref(client);
	client->fd = fd;
	client->accept_time = time(NULL);
	optlen = sizeof(client->sendbufsize);
	getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &client->sendbufsize, &optlen);
	LOGDEBUG("Client sendbufsize detected as %d", client->sendbufsize);

	event.data.u64 = client->id;
	event.events = EPOLLIN | EPOLLRDHUP | EPOLLONESHOT;
	if (unlikely(epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &event) < 0)) {
		LOGERR("Failed to epoll_ctl add in accept_client");
		dec_instance_ref(cdata, client);
		return 0;
	}

	return 1;
}

static int __drop_client(cdata_t *cdata, client_instance_t *client)
{
	int ret = -1;

	if (client->invalid)
		goto out;
	client->invalid = true;
	ret = client->fd;
	/* Closing the fd will automatically remove it from the epoll list */
	Close(client->fd);
	HASH_DEL(cdata->clients, client);
	DL_APPEND2(cdata->dead_clients, client, dead_prev, dead_next);
	/* This is the reference to this client's presence in the
	 * epoll list. */
	__dec_instance_ref(client);
	cdata->dead_generated++;
out:
	return ret;
}

static void stratifier_drop_id(const int64_t id)
{
	char buf[256];

	sprintf(buf, "dropclient=%"PRId64, id);
	send_proc(fdcxpool.stratifier, buf);
}

/* Complete the side effects after __drop_client has atomically invalidated and
 * unhashed a client under cdata->lock. Client must hold a reference count. */
static int finish_drop_client(client_instance_t *client, int fd)
{
	int64_t client_id = client->id;

	if (fd > -1) {
		LOGDEBUG("Connector dropped fd %d", fd);
		stratifier_drop_id(client_id);
	}

	return fd;
}

static void stratifier_drop_client(const client_instance_t *client)
{
	stratifier_drop_id(client->id);
}

/* Invalidate this instance. Remove them from the hashtables we look up
 * regularly but keep the instances in a linked list until their ref count
 * drops to zero when we can remove them lazily. Client must hold a reference
 * count. */
static int finish_invalidate_client(cdata_t *cdata, client_instance_t *client,
				    int ret)
{
	client_instance_t *dead, *tmp;

	ret = finish_drop_client(client, ret);
	stratifier_drop_client(client);

	/* Cull old unused clients lazily when there are no more reference
	 * counts for them. */
	ck_wlock(&cdata->lock);
	DL_FOREACH_SAFE2(cdata->dead_clients, dead, tmp, dead_next) {
		if (!dead->ref) {
			DL_DELETE2(cdata->dead_clients, dead, dead_prev, dead_next);
			LOGINFO("Connector recycling client %"PRId64, dead->id);
			/* We only close the client fd once we're sure there
			 * are no references to it left to prevent fds being
			 * reused on new and old clients. */
			nolinger_socket(dead->fd);
			Close(dead->fd);
			__recycle_client(cdata, dead);
		}
	}
	ck_wunlock(&cdata->lock);

	return ret;
}

static int invalidate_client(cdata_t *cdata, client_instance_t *client)
{
	int ret;

	ck_wlock(&cdata->lock);
	ret = __drop_client(cdata, client);
	ck_wunlock(&cdata->lock);
	return finish_invalidate_client(cdata, client, ret);
}

static void send_client(cdata_t *cdata, int64_t id, char *buf);

/* Caller holds cdata wlock. */

/* The stratifier trusts client_id, address and server as connector generated.
 * yyjson permits duplicate keys and returns the first match, so a key supplied
 * by the client would shadow the one we append. Remove any existing copies
 * before adding ours; yyjson_mut_obj_remove_key strips all duplicates of a
 * name, so one call each is enough. */
static void strip_reserved_keys(yyjson_mut_val *root, const bool strip_address)
{
	yyjson_mut_obj_remove_key(root, "client_id");
	yyjson_mut_obj_remove_key(root, "server");
	if (strip_address)
		yyjson_mut_obj_remove_key(root, "address");
}


/* Client is holding a reference count from being on the epoll list. Returns
 * true if we will still be receiving messages from this client. */
static bool parse_client_msg(cdata_t *cdata, client_instance_t *client)
{
	yyjson_doc *sdoc;
	int buflen, ret;
	char *eol;


retry:
	if (unlikely(client->bufofs > MAX_MSGSIZE)) {
		LOGNOTICE("Client id %"PRId64" fd %d overloaded buffer without EOL, disconnecting",
			client->id, client->fd);
		return false;
	}
	/* TLS sessions log their own end, 0 there is "nothing more now" */
	if (client->ssl) {
		ret = tls_read(client, client->buf + client->bufofs, MAX_MSGSIZE);
		if (ret < 1)
			return !ret;
	} else
		/* This read call is non-blocking since the socket is set to O_NOBLOCK */
		ret = read(client->fd, client->buf + client->bufofs, MAX_MSGSIZE);
	if (ret < 1) {
		if (likely(errno == EAGAIN || errno == EWOULDBLOCK || !ret))
			return true;
		LOGINFO("Client id %"PRId64" fd %d disconnected - recv fail with bufofs %lu ret %d errno %d %s",
			client->id, client->fd, client->bufofs, ret, errno, ret && errno ? strerror(errno) : "");
		return false;
	}
	client->bufofs += ret;
	/* Always keep the buffer null terminated as we use string functions
	 * on it below. There is always room for this as clients are bounded
	 * to MAX_MSGSIZE. */
	client->buf[client->bufofs] = '\0';
reparse:
	eol = memchr(client->buf, '\n', client->bufofs);
	if (!eol)
		goto retry;

	/* Do something useful with this message now */
	buflen = eol - client->buf + 1;
	if (unlikely(buflen > MAX_MSGSIZE)) {
		LOGNOTICE("Client id %"PRId64" fd %d message oversize, disconnecting", client->id, client->fd);
		return false;
	}

	/* Filter out non- or incomplete json */
	if (unlikely(client->buf[0] != '{' ||
	    !(sdoc = yyjson_read(client->buf, strlen(client->buf), YYJSON_READ_STOP_WHEN_DONE)))) {
		char *buf = strdup("Invalid JSON, disconnecting\n");

		LOGINFO("Client id %"PRId64" sent invalid json message %s", client->id, client->buf);
		send_client(cdata, client->id, buf);
		return false;
	} else {
		yyjson_mut_doc *doc = yyjson_doc_mut_copy(sdoc, &ckyyalc);
		yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);

		yyjson_doc_free(sdoc);

		strip_reserved_keys(root, true);
		yyjson_mut_obj_add_sint(doc, root, "client_id", client->id);
		yyjson_mut_obj_add_str(doc, root, "address", client->address_name);
		yyjson_mut_obj_add_sint(doc, root, "server", client->server);

		/* This peer has delivered a complete, parseable message so it
		 * is speaking the protocol and is no longer reapable as idle. */
		ck_wlock(&cdata->lock);
		client->got_msg = true;
		ck_wunlock(&cdata->lock);

		/* Do not send messages of clients we've already dropped. We
		 * do this unlocked as the occasional false negative can be
		 * filtered by the stratifier. */
		if (likely(!client->invalid))
			stratifier_add_yyrecv(doc);
		else
			yyjson_mut_doc_free(doc);
	}
	client->bufofs -= buflen;
	if (client->bufofs)
		memmove(client->buf, client->buf + buflen, client->bufofs);
	client->buf[client->bufofs] = '\0';

	if (client->bufofs)
		goto reparse;
	goto retry;
}

static client_instance_t *ref_client_by_id(cdata_t *cdata, int64_t id)
{
	client_instance_t *client;

	ck_wlock(&cdata->lock);
	HASH_FIND_I64(cdata->clients, &id, client);
	if (client) {
		if (!client->invalid)
			__inc_instance_ref(client);
		else
			client = NULL;
	}
	ck_wunlock(&cdata->lock);

	return client;
}

/* Safely drop a client from a context that does not already hold a reference
 * to it, taking one for the duration. */
static void drop_client_by_id(cdata_t *cdata, const int64_t id)
{
	client_instance_t *client = ref_client_by_id(cdata, id);

	if (unlikely(!client))
		return;
	invalidate_client(cdata, client);
	dec_instance_ref(cdata, client);
}




static void client_event_processor(struct epoll_event *event)
{
	const uint32_t events = event->events;
	const uint64_t id = event->data.u64;
	cdata_t *cdata = fdcxpool.cdata;
	client_instance_t *client;

	client = ref_client_by_id(cdata, id);
	if (unlikely(!client)) {
		LOGNOTICE("Failed to find client by id %"PRId64" in receiver!", id);
		goto outnoclient;
	}
	/* We can have both messages and read hang ups so process the
	 * message first. EPOLLOUT comes only to a TLS handshake that waited
	 * for the socket to become writable. */
	if (likely(events & (EPOLLIN | EPOLLOUT))) {
		/* Rearm the client for epoll events if we have successfully
		 * parsed a message from it */
		if (unlikely(!parse_client_msg(cdata, client))) {
			invalidate_client(cdata, client);
			goto out;
		}
	}
	if (unlikely(events & EPOLLERR)) {
		socklen_t errlen = sizeof(int);
		int error = 0;

		/* See what type of error this is and raise the log
			* level of the message if it's unexpected. */
		getsockopt(client->fd, SOL_SOCKET, SO_ERROR, (void *)&error, &errlen);
		if (error != 104) {
			LOGNOTICE("Client id %"PRId64" fd %d epollerr HUP in epoll with errno %d: %s",
					client->id, client->fd, error, strerror(error));
		} else {
			LOGINFO("Client id %"PRId64" fd %d epollerr HUP in epoll with errno %d: %s",
				client->id, client->fd, error, strerror(error));
		}
		invalidate_client(cdata, client);
	} else if (unlikely(events & EPOLLHUP)) {
		/* Client connection reset by peer */
		LOGINFO("Client id %"PRId64" fd %d HUP in epoll", client->id, client->fd);
		invalidate_client(cdata, client);
	} else if (unlikely(events & EPOLLRDHUP)) {
		/* Client disconnected by peer */
		LOGINFO("Client id %"PRId64" fd %d RDHUP in epoll", client->id, client->fd);
		invalidate_client(cdata, client);
	}
out:
	if (likely(!client->invalid)) {
		/* Rearm the fd in the epoll list if it's still active */
		event->data.u64 = id;
		event->events = EPOLLIN | EPOLLRDHUP | EPOLLONESHOT;
		if (unlikely(client->tls_want_write))
			event->events |= EPOLLOUT;
		epoll_ctl(cdata->epfd, EPOLL_CTL_MOD, client->fd, event);
	}
	dec_instance_ref(cdata, client);
outnoclient:
	free(event);
}

/* Seconds a connected socket may go without delivering a single complete
 * protocol message before it is reaped, matching the stratifier's existing
 * policy for clients that connect but never authorise. */
#define IDLE_ACCEPT_TIMEOUT 60
/* Maximum clients reaped per sweep. Any remainder is caught on the next pass,
 * which keeps the instance lock held briefly and avoids allocating under it. */
#define IDLE_REAP_BATCH 128

/* True if this socket has outlived its pre-session deadline. Caller holds
 * cdata->lock so event-worker phase transitions cannot race this snapshot.
 * timeout/why are populated on true (and on SV2 true-paths) for the reap log. */
static bool client_pre_session_expired(const client_instance_t *client,
				       time_t now_t, int *timeout,
				       const char **why)
{
	*timeout = IDLE_ACCEPT_TIMEOUT;
	*why = "without a message";
	if (likely(client->got_msg))
		return false;
	return now_t - client->accept_time > IDLE_ACCEPT_TIMEOUT;
}

/* Reap sockets that connected but have never become a real session.
 * A stratum_instance_t is only created once a whole message reaches the
 * stratifier, so these are invisible to the stratifier's unauthorised client
 * reaper while still holding an fd and a maxclients slot. */
static void reap_idle_clients(cdata_t *cdata)
{
	int64_t ids[IDLE_REAP_BATCH];
	client_instance_t *client, *tmp;
	time_t now_t = time(NULL);
	int nids = 0, i, timeout;
	const char *why;

	ck_rlock(&cdata->lock);
	HASH_ITER(hh, cdata->clients, client, tmp) {
		if (client->invalid)
			continue;
		if (likely(!client_pre_session_expired(client, now_t, &timeout, &why)))
			continue;
		ids[nids++] = client->id;
		if (unlikely(nids >= IDLE_REAP_BATCH))
			break;
	}
	ck_runlock(&cdata->lock);

	for (i = 0; i < nids; i++) {
		bool expired;

		client = ref_client_by_id(cdata, ids[i]);
		if (unlikely(!client))
			continue;
		int fd = -1;

		/* The final phase check and invalidation are one atomic operation
		 * against event-worker progress updates. */
		ck_wlock(&cdata->lock);
		expired = client_pre_session_expired(client, now_t, &timeout, &why);
		if (expired)
			fd = __drop_client(cdata, client);
		ck_wunlock(&cdata->lock);
		if (!expired) {
			dec_instance_ref(cdata, client);
			continue;
		}
		/* A concurrent invalidator may have won before the write lock. */
		if (fd < 0) {
			dec_instance_ref(cdata, client);
			continue;
		}
		LOGNOTICE("Reaping client id %"PRId64" %s idle %s for %d seconds",
			  client->id, client->address_name, why, timeout);
		finish_invalidate_client(cdata, client, fd);
		dec_instance_ref(cdata, client);
	}
}


/* Waits on fds ready to read on from the list stored in conn_instance and
 * handles the incoming messages */
static void *receiver(void *arg)
{
	time_t last_reap = time(NULL);
	cdata_t *cdata = (cdata_t *)arg;
	struct epoll_event *event = ckzalloc(sizeof(struct epoll_event));
	uint64_t serverfds, i;
	int ret, epfd;

	rename_proc("creceiver");

	epfd = cdata->epfd = epoll_create1(EPOLL_CLOEXEC);
	if (epfd < 0) {
		LOGEMERG("FATAL: Failed to create epoll in receiver");
		goto out;
	}
	serverfds = fdcxpool.serverurls;
	/* Add all the serverfds to the epoll */
	for (i = 0; i < serverfds; i++) {
		/* The small values will be less than the first client ids */
		event->data.u64 = i;
		event->events = EPOLLIN | EPOLLRDHUP;
		ret = epoll_ctl(epfd, EPOLL_CTL_ADD, cdata->serverfd[i], event);
		if (ret < 0) {
			LOGEMERG("FATAL: Failed to add epfd %d to epoll_ctl", epfd);
			goto out;
		}
	}

	/* Wait for the stratifier to be ready for us */
	while (!fdcxpool.stratifier_ready)
		cksleep_ms(10);

	while (42) {
		uint64_t edu64;
		time_t now_t;

		while (unlikely(!cdata->accept))
			cksleep_ms(10);
		ret = epoll_wait(epfd, event, 1, 1000);
		/* The epoll timeout gives us a roughly once per second tick to
		 * sweep idle sockets on without a dedicated thread. Rate limit
		 * it since a busy pool returns from epoll_wait immediately. */
		now_t = time(NULL);
		if (now_t != last_reap) {
			last_reap = now_t;
			reap_idle_clients(cdata);
			tls_check_reload(cdata, now_t);
		}
		if (unlikely(ret < 1)) {
			if (unlikely(ret == -1)) {
				LOGEMERG("FATAL: Failed to epoll_wait in receiver");
				break;
			}
			/* Nothing to service, still very unlikely */
			continue;
		}
		edu64 = event->data.u64;
		if (edu64 < serverfds) {
			ret = accept_client(cdata, epfd, edu64);
			if (unlikely(ret < 0)) {
				LOGEMERG("FATAL: Failed to accept_client in receiver");
				break;
			}
			continue;
		}
		/* Event structure is handed off to client_event_processor
		 * here to be freed so we need to allocate a new one */
		ckmsgq_add(cdata->cevents, event);
		event = ckzalloc(sizeof(struct epoll_event));
	}
out:
	/* We shouldn't get here unless there's an error */
	return NULL;
}

/* Send a sender_send message and return true if we've finished sending it or
 * are unable to send any more. */
static bool send_sender_send(cdata_t *cdata, sender_send_t *sender_send)
{
	client_instance_t *client = sender_send->client;
	time_t now_t;

	if (unlikely(client->invalid))
		goto out_true;

	/* Make sure we only send one message at a time to each client */
	if (unlikely(client->sending && client->sending != sender_send))
		return false;

	client->sending = sender_send;
	now_t = time(NULL);


	/* Increase sendbufsize to match large messages sent to clients - this
	 * usually only applies to clients as mining nodes. */
	if (unlikely(!fdcxpool.wmem_warn && sender_send->len > client->sendbufsize))
		client->sendbufsize = set_sendbufsize(client->fd, sender_send->len);

	while (sender_send->len) {
		int ret;

		if (client->ssl)
			ret = tls_write(client, sender_send->buf + sender_send->ofs, sender_send->len);
		else
			ret = write(client->fd, sender_send->buf + sender_send->ofs, sender_send->len);

		if (ret < 1) {
			/* Invalidate clients that block for more than 60 seconds */
			if (unlikely(client->blocked_time && now_t - client->blocked_time >= 60)) {
				LOGNOTICE("Client id %"PRId64" fd %d blocked for >60 seconds, disconnecting",
					  client->id, client->fd);
				invalidate_client(cdata, client);
				goto out_true;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK || !ret) {
				if (!client->blocked_time)
					client->blocked_time = now_t;
				return false;
			}
			LOGINFO("Client id %"PRId64" fd %d disconnected with write errno %d:%s",
				client->id, client->fd, errno, strerror(errno));
			invalidate_client(cdata, client);
			goto out_true;
		}
		sender_send->ofs += ret;
		sender_send->len -= ret;
		client->blocked_time = 0;
	}
out_true:
	client->sending = NULL;
	return true;
}

static void clear_sender_send(sender_send_t *sender_send, cdata_t *cdata)
{
	client_instance_t *client = sender_send->client;
	csender_t *cs = &cdata->csenders[(uint64_t)client->id % cdata->nsenders];

	/* Reverse the accounting taken in queue_sender_send under the same
	 * lock that applied it. */
	mutex_lock(&cs->lock);
	client->queued_bytes -= sender_send->qlen;
	if (unlikely(client->queued_bytes < 0))
		client->queued_bytes = 0;
	mutex_unlock(&cs->lock);

	dec_instance_ref(cdata, client);
	free(sender_send->buf);
	free(sender_send);
}

/* Use a thread to send queued messages, appending them to the sends list and
 * iterating over all of them, attempting to send them all non-blocking to
 * only send to those clients ready to receive data. */
static void *sender(void *arg)
{
	csender_t *cs = (csender_t *)arg;
	cdata_t *cdata = cs->cdata;
	sender_send_t *sends = NULL;
	char procname[16];

	snprintf(procname, sizeof(procname), "csender%d", cs->id);
	rename_proc(procname);

	while (42) {
		int64_t sends_queued = 0, sends_size = 0;
		sender_send_t *sending, *tmp;

		/* Check all sends to see if they can be written out */
		DL_FOREACH_SAFE(sends, sending, tmp) {
			if (send_sender_send(cdata, sending)) {
				DL_DELETE(sends, sending);
				clear_sender_send(sending, cdata);
			} else {
				sends_queued++;
				sends_size += sizeof(sender_send_t) + sending->len + 1;
			}
		}

		mutex_lock(&cs->lock);
		cs->sends_delayed += sends_queued;
		cs->sends_queued = sends_queued;
		cs->sends_size = sends_size;
		/* Poll every 10ms if there are no new sends. */
		if (!cs->sends) {
			const ts_t polltime = {0, 10000000};
			ts_t timeout_ts;

			ts_realtime(&timeout_ts);
			timeraddspec(&timeout_ts, &polltime);
			cond_timedwait(&cs->cond, &cs->lock, &timeout_ts);
		}
		if (cs->sends) {
			DL_CONCAT(sends, cs->sends);
			cs->sends = NULL;
		}
		mutex_unlock(&cs->lock);
	}
	/* We shouldn't get here unless there's an error */
	return NULL;
}

/* Append a pending send to the shard owning this client (client id modulo
 * nsenders) and wake that sender thread. A given client always maps to the
 * same shard, keeping its send state single-writer. */
/* Bytes queued but unsent to one client before it is considered unable to keep
 * up and dropped. Overridden by the maxsendqueue config option. */
#define DEFAULT_SENDQUEUE_LIMIT (1024 * 1024)

static int64_t client_sendqueue_limit(const client_instance_t *client)
{
	int64_t limit;

	if (fdcxpool.maxsendqueue > 0)
		return fdcxpool.maxsendqueue;
	/* Scale with the socket send buffer so clients on fat links are not
	 * penalised, with a floor for the common case. */
	limit = (int64_t)client->sendbufsize * 4;
	if (limit < DEFAULT_SENDQUEUE_LIMIT)
		limit = DEFAULT_SENDQUEUE_LIMIT;
	return limit;
}

static void queue_sender_send(cdata_t *cdata, client_instance_t *client,
			      sender_send_t *sender_send)
{
	csender_t *cs = &cdata->csenders[(uint64_t)client->id % cdata->nsenders];
	int64_t queued;

	sender_send->qlen = sender_send->len;

	mutex_lock(&cs->lock);
	cs->sends_generated++;
	client->queued_bytes += sender_send->qlen;
	queued = client->queued_bytes;
	DL_APPEND(cs->sends, sender_send);
	pthread_cond_signal(&cs->cond);
	mutex_unlock(&cs->lock);

	/* A client that reads just enough to keep resetting the blocked
	 * timeout can otherwise accumulate queued messages without bound, so
	 * cap the queue independently of blocked_time. Drop outside the send
	 * lock as invalidate_client takes the instance lock. */
	if (unlikely(queued > client_sendqueue_limit(client) && !client->invalid)) {
		LOGNOTICE("Client id %"PRId64" fd %d %s exceeded send queue limit with %"PRId64
			  " bytes queued, disconnecting", client->id, client->fd,
			  client->address_name, queued);
		drop_client_by_id(cdata, client->id);
	}
}



/* Send a client by id a heap allocated buffer, allowing this function to
 * free the ram. */
static void send_client(cdata_t *cdata, const int64_t id, char *buf)
{
	sender_send_t *sender_send;
	client_instance_t *client;
	int len;

	if (unlikely(!buf)) {
		LOGWARNING("Connector send_client sent a null buffer");
		return;
	}
	len = strlen(buf);
	if (unlikely(!len)) {
		LOGWARNING("Connector send_client sent a zero length buffer");
		free(buf);
		return;
	}

	/* Grab a reference to this client until the sender_send has
	 * completed processing. */
	client = ref_client_by_id(cdata, id);
	if (unlikely(!client)) {
		LOGINFO("Connector failed to find client id %"PRId64" to send to", id);
		stratifier_drop_id(id);
		free(buf);
		return;
	}

	sender_send = ckzalloc(sizeof(sender_send_t));
	sender_send->client = client;
	sender_send->buf = buf;
	sender_send->len = len;

	queue_sender_send(cdata, client, sender_send);
}

static void
_send_client_yyjson(cdata_t *cdata, int64_t client_id, yyjson_mut_doc *doc,
		    const char *file, const char *func, const int line)
{
	char *msg;

	if (unlikely(!doc)) {
		LOGWARNING("_send_client_yyjson received NULL doc from %s %s:%d", file, func, line);
		return;
	}

	msg = yyjson_mut_write(doc, YYJSON_WRITE_NEWLINE_AT_END, NULL);
	send_client(cdata, client_id, msg);
	yyjson_mut_doc_free(doc);
}

#define send_client_yyjson(cdata, client_id, doc) \
	_send_client_yyjson(cdata, client_id, doc, __FILE__, __func__, __LINE__)

static bool client_exists(cdata_t *cdata, int64_t id)
{
	client_instance_t *client;

	ck_rlock(&cdata->lock);
	HASH_FIND_I64(cdata->clients, &id, client);
	ck_runlock(&cdata->lock);

	return !!client;
}







static void client_yymessage_processor(yyjson_mut_doc *doc)
{
	cdata_t *cdata = fdcxpool.cdata;
	yyjson_mut_val *root;
	int64_t client_id;

	if (unlikely(!doc)) {
		LOGWARNING("client_yymessage_processor received NULL doc");
		return;
	}
	root = yyjson_mut_doc_get_root(doc);
	/* Extract the client id from the json message and remove its entry */
	client_id = yyjson_mut_get_num(yyjson_mut_obj_get(root, "client_id"));
	yyjson_mut_obj_remove_key(root, "client_id");
	send_client_yyjson(cdata, client_id, doc);
}

void _connector_add_yymessage(yyjson_mut_doc *doc, const char *file,
			     const char *func, const int line)
{
	cdata_t *cdata = fdcxpool.cdata;

	if (unlikely(!doc)) {
		LOGWARNING("_connector_add_yymessage received NULL doc from %s %s:%d",
			   file, func, line);
		return;
	}

	ckmsgq_add(cdata->cympq, doc);
}

char *connector_stats(void *data, const int runtime)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(&ckyyalc);
	yyjson_mut_val *root = yyjson_mut_obj(doc), *subval;
	client_instance_t *client;
	int objects, generated;
	cdata_t *cdata = data;
	sender_send_t *send;
	int64_t memsize;
	char *buf;

	yyjson_mut_doc_set_root(doc, root);

	if (runtime)
		yyjson_mut_obj_add_int(doc, root, "runtime", runtime);

	ck_rlock(&cdata->lock);
	objects = HASH_COUNT(cdata->clients);
	memsize = SAFE_HASH_OVERHEAD(cdata->clients) + sizeof(client_instance_t) * objects;
	generated = cdata->clients_generated;
	ck_runlock(&cdata->lock);

	subval = yyjson_mut_pack_val(doc, "{si,sI,si}", "count", objects, "memory", memsize, "generated", generated);
	yyjson_mut_obj_add_val(doc, root, "clients", subval);

	ck_rlock(&cdata->lock);
	DL_COUNT2(cdata->dead_clients, client, objects, dead_next);
	generated = cdata->dead_generated;
	ck_runlock(&cdata->lock);

	memsize = objects * sizeof(client_instance_t);
	subval = yyjson_mut_pack_val(doc, "{si,sI,si}", "count", objects, "memory", memsize, "generated", generated);
	yyjson_mut_obj_add_val(doc, root, "dead", subval);

	objects = 0;
	memsize = 0;

	/* Aggregate the pending-send and stats counters across all shards. */
	{
		int64_t sends_generated = 0, sends_queued = 0, sends_size = 0, sends_delayed = 0;
		int i;

		for (i = 0; i < cdata->nsenders; i++) {
			csender_t *cs = &cdata->csenders[i];

			mutex_lock(&cs->lock);
			DL_FOREACH(cs->sends, send) {
				objects++;
				memsize += sizeof(sender_send_t) + send->len + 1;
			}
			sends_generated += cs->sends_generated;
			sends_queued += cs->sends_queued;
			sends_size += cs->sends_size;
			sends_delayed += cs->sends_delayed;
			mutex_unlock(&cs->lock);
		}
		subval = yyjson_mut_pack_val(doc, "{si,sI,sI}", "count", objects, "memory", memsize, "generated", sends_generated);
		yyjson_mut_obj_add_val(doc, root, "sends", subval);

		subval = yyjson_mut_pack_val(doc, "{sI,sI,sI}", "count", sends_queued, "memory", sends_size, "generated", sends_delayed);
		yyjson_mut_obj_add_val(doc, root, "delays", subval);
	}

	buf = yyjson_mut_write(doc, 0, NULL);
	yyjson_mut_doc_free(doc);
	LOGNOTICE("Connector stats: %s", buf);
	return buf;
}

void connector_send_fd(const int fdno, const int sockd)
{
	cdata_t *cdata = fdcxpool.cdata;

	if (fdno > -1 && fdno < fdcxpool.serverurls)
		send_fd(cdata->serverfd[fdno], sockd);
	else
		LOGWARNING("Connector asked to send invalid fd %d", fdno);
}

static void connector_loop(proc_instance_t *pi, cdata_t *cdata)
{
	unix_msg_t *umsg = NULL;
	int64_t client_id;
	int ret = 0;
	char *buf;

retry:
	if (umsg) {
		Close(umsg->sockd);
		free(umsg->buf);
		dealloc(umsg);
	}

	do {
		umsg = get_unix_msg(pi);
	} while (!umsg);

	buf = umsg->buf;
	LOGDEBUG("Connector received message: %s", buf);
	/* The bulk of the messages will be json messages to send to clients
	 * so look for them first. */
	if (likely(buf[0] == '{')) {
		yyjson_doc *sdoc = yyjson_read(buf, strlen(buf), YYJSON_READ_STOP_WHEN_DONE);

		if (likely(sdoc)) {
			yyjson_mut_doc *doc = yyjson_doc_mut_copy(sdoc, &ckyyalc);
			yyjson_doc_free(sdoc);
			ckmsgq_add(cdata->cympq, doc);
		}
	} else if (cmdmatch(buf, "dropclient")) {
		client_instance_t *client;

		ret = sscanf(buf, "dropclient=%"PRId64, &client_id);
		if (ret < 0) {
			LOGDEBUG("Connector failed to parse dropclient command: %s", buf);
			goto retry;
		}
		client = ref_client_by_id(cdata, client_id);
		if (unlikely(!client)) {
			LOGINFO("Connector failed to find client id %"PRId64" to drop", client_id);
			goto retry;
		}
		ret = invalidate_client(cdata, client);
		dec_instance_ref(cdata, client);
		if (ret >= 0)
			LOGINFO("Connector dropped client id: %"PRId64, client_id);
	} else if (cmdmatch(buf, "testclient")) {
		ret = sscanf(buf, "testclient=%"PRId64, &client_id);
		if (unlikely(ret < 0)) {
			LOGDEBUG("Connector failed to parse testclient command: %s", buf);
			goto retry;
		}
		if (client_exists(cdata, client_id))
			goto retry;
		LOGINFO("Connector detected non-existent client id: %"PRId64, client_id);
		stratifier_drop_id(client_id);
	} else if (cmdmatch(buf, "ping")) {
		LOGDEBUG("Connector received ping request");
		send_unix_msg(umsg->sockd, "pong");
	} else if (cmdmatch(buf, "accept")) {
		LOGDEBUG("Connector received accept signal");
		cdata->accept = true;
	} else if (cmdmatch(buf, "reject")) {
		LOGDEBUG("Connector received reject signal");
		cdata->accept = false;
	} else if (cmdmatch(buf, "stats")) {
		char *msg;

		LOGDEBUG("Connector received stats request");
		msg = connector_stats(cdata, 0);
		send_unix_msg(umsg->sockd, msg);
	} else if (cmdmatch(buf, "loglevel")) {
		sscanf(buf, "loglevel=%d", &fdcxpool.loglevel);
	} else if (cmdmatch(buf, "getxfd")) {
		int fdno = -1;

		sscanf(buf, "getxfd%d", &fdno);
		if (fdno > -1 && fdno < fdcxpool.serverurls)
			send_fd(cdata->serverfd[fdno], umsg->sockd);
	} else
		LOGWARNING("Unhandled connector message: %s", buf);
	goto retry;
}

void *connector(void *arg)
{
	proc_instance_t *pi = (proc_instance_t *)arg;
	cdata_t *cdata = ckzalloc(sizeof(cdata_t));
	char newurl[INET6_ADDRSTRLEN], newport[8];
	int threads, sockd, i, tries = 0;

	rename_proc(pi->processname);
	LOGWARNING("%s connector starting", fdcxpool.name);
	fdcxpool.cdata = cdata;

	/* serverurls always set in main: explicit SV1 and/or SV2, or one default SV1. */
	cdata->serverfd = ckalloc(sizeof(int *) * fdcxpool.serverurls);

	/* TLS servers need their certificate before any client comes */
	for (i = 0; i < fdcxpool.serverurls; i++) {
		if (!fdcxpool.server_tls || !fdcxpool.server_tls[i])
			continue;
		cdata->tls_ctx = tls_load_ctx();
		if (!cdata->tls_ctx)
			goto out;
		cdata->tls_certtime = file_mtime(fdcxpool.tlscert);
		cdata->tls_keytime = file_mtime(fdcxpool.tlskey);
		cdata->tls_checked = time(NULL);
		LOGWARNING("TLS certificate %s loaded, TLS 1.3", fdcxpool.tlscert);
		break;
	}

	for (i = 0; i < fdcxpool.serverurls; i++) {
		char oldurl[INET6_ADDRSTRLEN], oldport[8];
		char *serverurl = fdcxpool.serverurl[i];
		const char *kind = fdcxpool.server_tls && fdcxpool.server_tls[i] ? "SV1 TLS" : "SV1";
		int port;

		if (!url_from_serverurl(serverurl, newurl, newport)) {
			LOGWARNING("Failed to extract resolved url from %s", serverurl);
			goto out;
		}
		port = atoi(newport);
		/* All high port servers are treated as highdiff ports (SV1 and
		 * SV2). Mirrored by report_config() for --testconfig, which
		 * never gets this far; keep the two rules in step. */
		if (port > 4000 && fdcxpool.server_highdiff) {
			LOGNOTICE("Highdiff server %s", serverurl);
			fdcxpool.server_highdiff[i] = true;
		}
		sockd = fdcxpool.oldconnfd[i];
		if (url_from_socket(sockd, oldurl, oldport)) {
			if (strcmp(newurl, oldurl) || strcmp(newport, oldport)) {
				LOGWARNING("Handed over socket url %s:%s does not match config %s:%s, creating new socket",
					   oldurl, oldport, newurl, newport);
				Close(sockd);
			}
		}

		do {
			if (sockd > 0)
				break;
			sockd = bind_socket(newurl, newport);
			if (sockd > 0)
				break;
			LOGWARNING("Connector failed to bind to socket, retrying in 5s");
			sleep(5);
		} while (++tries < 25);

		if (sockd < 0) {
			LOGERR("Connector failed to bind to socket for 2 minutes");
			goto out;
		}
		if (listen(sockd, 8192) < 0) {
			LOGERR("Connector failed to listen on socket");
			Close(sockd);
			goto out;
		}
		cdata->serverfd[i] = sockd;
		LOGWARNING("Bound serverurl[%d]: %s (%s)", i, serverurl, kind);
	}

	if (tries)
		LOGWARNING("Connector successfully bound after retries");


	cdata->cympq = create_ckmsgq("cympq", &client_yymessage_processor);

	cklock_init(&cdata->lock);
	cdata->pi = pi;
	cdata->nfds = 0;
	/* Set the client id to the highest serverurl count to distinguish
	 * them from the server fds in epoll. */
	cdata->client_ids = fdcxpool.serverurls;
	threads = sysconf(_SC_NPROCESSORS_ONLN) / 2 ? : 1;
	cdata->nsenders = threads;
	cdata->csenders = ckzalloc(sizeof(csender_t) * cdata->nsenders);
	for (i = 0; i < cdata->nsenders; i++) {
		csender_t *cs = &cdata->csenders[i];

		cs->cdata = cdata;
		cs->id = i;
		mutex_init(&cs->lock);
		cond_init(&cs->cond);
		create_pthread(&cs->pth, sender, cs);
	}
	cdata->cevents = create_ckmsgqs("cevent", &client_event_processor, threads);
	create_pthread(&cdata->pth_receiver, receiver, cdata);
	cdata->start_time = time(NULL);

	fdcxpool.connector_ready = true;
	LOGWARNING("%s connector ready", fdcxpool.name);

	connector_loop(pi, cdata);
out:
	/* We should never get here unless there's a fatal error */
	LOGEMERG("Connector failure, shutting down");
	exit(1);
	return NULL;
}
