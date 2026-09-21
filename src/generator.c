/*
 * Copyright 2014-2017,2023,2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 */

#include "config.h"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

#include "fdcxpool.h"
#include "libfdcxpool.h"
#include "generator.h"
#include "stratifier.h"
#include "fdcx_node.h"
#include "uthash.h"
#include "utlist.h"

/* Private data for the generator */
struct generator_data {
	server_instance_t *current_si; // Current server instance
};

typedef struct generator_data gdata_t;

/* Use a temporary fd when testing server_alive to avoid races on cs->fd */
static bool server_alive(server_instance_t *si, bool pinging)
{
	char *userpass = NULL;
	bool ret = false;
	connsock_t *cs;
	gbtbase_t gbt;
	int fd;

	if (si->alive)
		return true;
	cs = &si->cs;
	if (!extract_sockaddr(si->url, &cs->url, &cs->port)) {
		LOGWARNING("Failed to extract address from %s", si->url);
		return ret;
	}
	userpass = strdup(si->auth);
	realloc_strcat(&userpass, ":");
	realloc_strcat(&userpass, si->pass);
	dealloc(cs->auth);
	cs->auth = http_base64(userpass);
	if (!cs->auth) {
		LOGWARNING("Failed to create base64 auth from %s", userpass);
		dealloc(userpass);
		return ret;
	}
	dealloc(userpass);

	fd = connect_socket(cs->url, cs->port);
	if (fd < 0) {
		if (!pinging)
			LOGWARNING("Failed to connect socket to %s:%s !", cs->url, cs->port);
		return ret;
	}

	/* Test we can connect, authorise and get a block template */
	if (!gen_gbtbase(cs, &gbt)) {
		if (!pinging) {
			LOGINFO("Failed to get test block template from %s:%s!",
				cs->url, cs->port);
		}
		goto out;
	}
	clear_gbtbase(&gbt);
	if (unlikely(fdcxpool.btcsolo && !fdcxpool.btcaddress)) {
		/* If no btcaddress is specified in solobtc mode, choose one of
		 * the donation addresses from mainnet, testnet, or regtest for
		 * coinbase validation later on, although it will not be used
		 * for mining. */
		if (validate_address(cs, fdcxpool.donaddress, &fdcxpool.script, &fdcxpool.segwit))
			fdcxpool.btcaddress = fdcxpool.donaddress;
		else if (validate_address(cs, fdcxpool.tndonaddress, &fdcxpool.script, &fdcxpool.segwit))
			fdcxpool.btcaddress = fdcxpool.tndonaddress;
		else if (validate_address(cs, fdcxpool.rtdonaddress, &fdcxpool.script, &fdcxpool.segwit))
			fdcxpool.btcaddress = fdcxpool.rtdonaddress;
	}

	if (!validate_address(cs, fdcxpool.btcaddress, &fdcxpool.script, &fdcxpool.segwit)) {
		LOGWARNING("Invalid btcaddress: %s !", fdcxpool.btcaddress);
		goto out;
	}
	si->alive = cs->alive = ret = true;
	LOGWARNING("Server alive: %s:%s", cs->url, cs->port);
out:
	/* Close the file handle */
	close(fd);
	return ret;
}

/* Find the highest priority server alive and return it */
static server_instance_t *live_server(gdata_t *gdata)
{
	server_instance_t *alive = NULL;
	connsock_t *cs;
	int i;

	LOGDEBUG("Attempting to connect to fdcxd");
retry:
	/* First find a server that is already flagged alive if possible
	 * without blocking on server_alive() */
	for (i = 0; i < fdcxpool.btcds; i++) {
		server_instance_t *si = fdcxpool.servers[i];
		cs = &si->cs;

		if (si->alive) {
			alive = si;
			goto living;
		}
	}

	/* No servers flagged alive, try to connect to them blocking */
	for (i = 0; i < fdcxpool.btcds; i++) {
		server_instance_t *si = fdcxpool.servers[i];

		if (server_alive(si, false)) {
			alive = si;
			goto living;
		}
	}
	LOGWARNING("CRITICAL: No fdcxd nodes active!");
	sleep(5);
	goto retry;
living:
	gdata->current_si = alive;
	cs = &alive->cs;
	LOGINFO("Connected to live server %s:%s", cs->url, cs->port);
	send_proc(fdcxpool.connector, alive ? "accept" : "reject");
	return alive;
}

static void kill_server(server_instance_t *si)
{
	connsock_t *cs;

	if (!si) // This shouldn't happen
		return;

	LOGNOTICE("Killing server");
	cs = &si->cs;
	Close(cs->fd);
	empty_buffer(cs);
	dealloc(cs->url);
	dealloc(cs->port);
	dealloc(cs->auth);
}

static void clear_unix_msg(unix_msg_t **umsg)
{
	if (*umsg) {
		Close((*umsg)->sockd);
		free((*umsg)->buf);
		free(*umsg);
		*umsg = NULL;
	}
}

bool generator_submitblock(const char *buf)
{
	gdata_t *gdata = fdcxpool.gdata;
	server_instance_t *si;
	bool warn = false;
	connsock_t *cs;

	while (unlikely(!(si = gdata->current_si))) {
		if (!warn)
			LOGWARNING("No live current server in generator_blocksubmit! Resubmitting indefinitely!");
		warn = true;
		cksleep_ms(10);
	}
	cs = &si->cs;
	LOGNOTICE("Submitting block data!");
	return submit_block(cs, buf);
}

void generator_preciousblock(const char *hash)
{
	gdata_t *gdata = fdcxpool.gdata;
	server_instance_t *si;
	connsock_t *cs;

	if (unlikely(!(si = gdata->current_si))) {
		LOGWARNING("No live current server in generator_get_blockhash");
		return;
	}
	cs = &si->cs;
	precious_block(cs, hash);
}

bool generator_get_blockhash(int height, char *hash)
{
	gdata_t *gdata = fdcxpool.gdata;
	server_instance_t *si;
	connsock_t *cs;

	if (unlikely(!(si = gdata->current_si))) {
		LOGWARNING("No live current server in generator_get_blockhash");
		return false;
	}
	cs = &si->cs;
	return get_blockhash(cs, height, hash);
}

static void gen_loop(proc_instance_t *pi)
{
	server_instance_t *si = NULL, *old_si;
	unix_msg_t *umsg = NULL;
	char *buf = NULL;
	connsock_t *cs;
	gbtbase_t gbt;
	char hash[68];

reconnect:
	clear_unix_msg(&umsg);
	old_si = si;
	si = live_server(fdcxpool.gdata);
	if (!si)
		goto out;
	if (unlikely(!fdcxpool.generator_ready)) {
		fdcxpool.generator_ready = true;
		LOGWARNING("%s generator ready", fdcxpool.name);
	}

	cs = &si->cs;
	if (!old_si)
		LOGWARNING("Connected to fdcxd: %s:%s", cs->url, cs->port);
	else if (si != old_si)
		LOGWARNING("Failed over to fdcxd: %s:%s", cs->url, cs->port);

retry:
	clear_unix_msg(&umsg);

	do {
		umsg = get_unix_msg(pi);
	} while (!umsg);

	if (unlikely(!si->alive)) {
		LOGWARNING("%s:%s fdcxd socket invalidated, will attempt failover", cs->url, cs->port);
		goto reconnect;
	}

	buf = umsg->buf;
	LOGDEBUG("Generator received request: %s", buf);
	if (cmdmatch(buf, "getbase")) {
		if (!gen_gbtbase(cs, &gbt)) {
			LOGWARNING("Failed to get block template from %s:%s",
				   cs->url, cs->port);
			si->alive = cs->alive = false;
			send_unix_msg(umsg->sockd, "Failed");
			goto reconnect;
		} else {
			char *s = yyjson_write(gbt.gbtdoc, 0, NULL);

			send_unix_msg(umsg->sockd, s);
			free(s);
			clear_gbtbase(&gbt);
		}
	} else if (cmdmatch(buf, "getbest")) {
		if (si->notify)
			send_unix_msg(umsg->sockd, "notify");
		else if (!get_bestblockhash(cs, hash)) {
			LOGINFO("No best block hash support from %s:%s",
				cs->url, cs->port);
			si->alive = cs->alive = false;
			send_unix_msg(umsg->sockd, "failed");
		} else {
			send_unix_msg(umsg->sockd, hash);
		}
	} else if (cmdmatch(buf, "getlast")) {
		int height;

		if (si->notify)
			send_unix_msg(umsg->sockd, "notify");
		else if ((height = get_blockcount(cs)) == -1) {
			si->alive = cs->alive = false;
			send_unix_msg(umsg->sockd,  "failed");
			goto reconnect;
		} else {
			LOGDEBUG("Height: %d", height);
			if (!get_blockhash(cs, height, hash)) {
				si->alive = cs->alive = false;
				send_unix_msg(umsg->sockd, "failed");
				goto reconnect;
			} else {
				send_unix_msg(umsg->sockd, hash);
				LOGDEBUG("Hash: %s", hash);
			}
		}
	} else if (cmdmatch(buf, "submitblock:")) {
		char blockmsg[80];
		bool ret;

		/* cmdmatch only checks the prefix, so a short message would
		 * over-read and write the memset below out of bounds. */
		if (unlikely(strlen(buf) < 12 + 64 + 1)) {
			LOGWARNING("Got too short submitblock message");
			goto retry;
		}
		LOGNOTICE("Submitting block data!");
		ret = submit_block(cs, buf + 12 + 64 + 1);
		memset(buf + 12 + 64, 0, 1);
		sprintf(blockmsg, "%sblock:%s", ret ? "" : "no", buf + 12);
		send_proc(fdcxpool.stratifier, blockmsg);
	} else if (cmdmatch(buf, "reconnect")) {
		goto reconnect;
	} else if (cmdmatch(buf, "loglevel")) {
		sscanf(buf, "loglevel=%d", &fdcxpool.loglevel);
	} else if (cmdmatch(buf, "ping")) {
		LOGDEBUG("Generator received ping request");
		send_unix_msg(umsg->sockd, "pong");
	}
	goto retry;

out:
	kill_server(si);
}

static void reconnect_generator(void)
{
	send_proc(fdcxpool.generator, "reconnect");
}

struct genwork *generator_getbase(void)
{
	gdata_t *gdata = fdcxpool.gdata;
	gbtbase_t *gbt = NULL;
	server_instance_t *si;
	connsock_t *cs;

	/* Use temporary variables to prevent deref while accessing */
	si = gdata->current_si;
	if (unlikely(!si)) {
		LOGWARNING("No live current server in generator_genbase");
		goto out;
	}
	cs = &si->cs;
	gbt = ckzalloc(sizeof(gbtbase_t));
	if (unlikely(!gen_gbtbase(cs, gbt))) {
		LOGWARNING("Failed to get block template from %s:%s", cs->url, cs->port);
		si->alive = cs->alive = false;
		reconnect_generator();
		dealloc(gbt);
	}
out:
	return gbt;
}

int generator_getbest(char *hash)
{
	gdata_t *gdata = fdcxpool.gdata;
	int ret = GETBEST_FAILED;
	server_instance_t *si;
	connsock_t *cs;

	si = gdata->current_si;
	if (unlikely(!si)) {
		LOGWARNING("No live current server in generator_getbest");
		goto out;
	}
	if (si->notify) {
		ret = GETBEST_NOTIFY;
		goto out;
	}
	cs = &si->cs;
	if (unlikely(!get_bestblockhash(cs, hash))) {
		LOGWARNING("Failed to get best block hash from %s:%s", cs->url, cs->port);
		goto out;
	}
	ret = GETBEST_SUCCESS;
out:
	return ret;
}

/* Is there a bitcoind we can ask anything of right now? Used to tell an
 * address bitcoind rejected apart from one we could not put to it at all. */
bool generator_alive(void)
{
	gdata_t *gdata = fdcxpool.gdata;

	return gdata && gdata->current_si;
}

bool generator_checkaddr(const char *addr, bool *script, bool *segwit)
{
	gdata_t *gdata = fdcxpool.gdata;
	server_instance_t *si;
	int ret = false;
	connsock_t *cs;

	si = gdata->current_si;
	if (unlikely(!si)) {
		LOGWARNING("No live current server in generator_checkaddr");
		goto out;
	}
	cs = &si->cs;
	ret = validate_address(cs, addr, script, segwit);
out:
	return ret;
}

char *generator_checktxn(const char *txn)
{
	yyjson_doc *doc;
	gdata_t *gdata = fdcxpool.gdata;
	server_instance_t *si;
	char *ret = NULL;
	connsock_t *cs;

	si = gdata->current_si;
	if (unlikely(!si)) {
		LOGWARNING("No live current server in generator_checkaddr");
		goto out;
	}
	cs = &si->cs;
	doc = validate_txn(cs, txn);
	if (!doc) {
		LOGWARNING("Invalid response to generator_checkaddr");
		goto out;
	}
	ret = yyjson_write(doc, 0, NULL);
	yyjson_doc_free(doc);
out:
	return ret;
}

char *generator_get_txn(const char *hash)
{
	gdata_t *gdata = fdcxpool.gdata;
	server_instance_t *si;
	char *ret = NULL;
	connsock_t *cs;

	si = gdata->current_si;
	if (unlikely(!si)) {
		LOGWARNING("No live current server in generator_get_txn");
		goto out;
	}
	cs = &si->cs;
	ret = get_txn(cs, hash);
out:
	return ret;
}

/* Check which servers are alive, maintaining a connection with them and
 * reconnect if a higher priority one is available. */
static void *server_watchdog(void __maybe_unused *arg)
{
	gdata_t *gdata = fdcxpool.gdata;

	rename_proc("swatchdog");

	pthread_detach(pthread_self());

	while (42) {
		server_instance_t *best = NULL;
		ts_t timer_t;
		int i;

		cksleep_prepare_r(&timer_t);
		for (i = 0; i < fdcxpool.btcds; i++) {
			server_instance_t *si  = fdcxpool.servers[i];

			/* Have we reached the current server? */
			if (server_alive(si, true) && !best)
				best = si;
		}
		if (best && best != gdata->current_si)
			send_proc(fdcxpool.generator, "reconnect");
		cksleep_ms_r(&timer_t, 5000);
	}
	return NULL;
}

static void setup_servers(void)
{
	pthread_t pth_watchdog;
	int i;

	fdcxpool.servers = ckalloc(sizeof(server_instance_t *) * fdcxpool.btcds);
	for (i = 0; i < fdcxpool.btcds; i++) {
		server_instance_t *si;
		connsock_t *cs;

		fdcxpool.servers[i] = ckzalloc(sizeof(server_instance_t));
		si = fdcxpool.servers[i];
		si->url = fdcxpool.btcdurl[i];
		si->auth = fdcxpool.btcdauth[i];
		si->pass = fdcxpool.btcdpass[i];
		si->notify = fdcxpool.btcdnotify[i];
		si->id = i;
		cs = &si->cs;
		cksem_init(&cs->sem);
		cksem_post(&cs->sem);
	}

	create_pthread(&pth_watchdog, server_watchdog, NULL);
}

static void server_mode(proc_instance_t *pi)
{
	int i;

	setup_servers();

	gen_loop(pi);

	for (i = 0; i < fdcxpool.btcds; i++) {
		server_instance_t *si = fdcxpool.servers[i];

		kill_server(si);
		dealloc(si);
	}
	dealloc(fdcxpool.servers);
}

void *generator(void *arg)
{
	proc_instance_t *pi = (proc_instance_t *)arg;
	gdata_t *gdata;

	rename_proc(pi->processname);
	LOGWARNING("%s generator starting", fdcxpool.name);
	gdata = ckzalloc(sizeof(gdata_t));
	fdcxpool.gdata = gdata;

	server_mode(pi);
	/* We should never get here unless there's a fatal error */
	LOGEMERG("Generator failure, shutting down");
	exit(1);
	return NULL;
}
