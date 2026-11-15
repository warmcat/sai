# you should create one file like this per vhost in /etc/sai/server/conf.d

{
	"vhosts": [{
		"name": "mydomain.com",
		"port": "4444",
		"host-ssl-key":  "/etc/letsencrypt/live/libwebsockets.org/privkey.pem",
		"host-ssl-cert": "/etc/letsencrypt/live/libwebsockets.org/fullchain.pem",
		"access-log": "/var/log/sai-server-access-log",
		"disable-no-protocol-ws-upgrades": "on",
		"enable-client-ssl": "on",
		"allow-non-tls": "1",

		"mounts": [
			{
				"mountpoint":		"/sai",
				"default":		"index.html",
				"origin":		"file:///usr/local/share/sai/assets",
				"origin":		"callback://com-warmcat-sai",
				"cache-max-age": 	"7200",
				"cache-reuse":		"1",
				"cache-revalidate":	"0",
				"cache-intermediaries":	"0",
	 			"extra-mimetypes": {
					".zip": "application/zip",
					".map": "application/json",
					".ttf": "application/x-font-ttf"
				}
			},
			{
				# semi-static cached avatar icons
				"mountpoint": "/sai/avatar",
				"origin": "callback://avatar-proxy",
				"cache-max-age": "2400",
				"cache-reuse": "1",
				"cache-revalidate": "0",
				"cache-intermediaries": "0"
			}
		],
		
		#
		# these headers, which will be sent on every transaction, make
		# recent browsers definitively ban any external script sources,
		# no matter what might manage to get injected later in the
		# page.  It's a last line of defence against any successful XSS.
		#
		
		"headers": [{
		        "content-security-policy": "default-src 'none'; img-src 'self' data:; script-src 'self'; font-src 'self'; style-src 'self'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'; form-action 'self';",
		        "x-content-type-options": "nosniff",
		        "x-xss-protection": "1; mode=block",
		        "referrer-policy": "no-referrer"
		}],

		"ws-protocols": [
		{"com-warmcat-sai": {
			# this is the lhs of the path to use, not a full filepath
			# the events go in ...-events.sqlite3 and the related
			# info for an event goes in its own database file in
			# ...-event-xxxx.sqlite3 where xxxx is the event uuid.
			#
			"database":		"/srv/sai/sai-master",

			# Optional: the most disk, in MiB, the per-event
			# ...-event-xxxx.sqlite3 dbs may use.  Over it, the
			# dbs of the oldest events are deleted, leaving only
			# their result in ...-events.sqlite3.  Unset or 0 means
			# no limit.  See "Limiting the disk used by event dbs"
			# in README.md
			#
			# "event-db-limit-mb":	"20000",
                        #
                        # the push hook notification script creates a JSON
                        # object and signs it with a secret... "notification-
                        # key" should match the secret the notification hook
                        # script has that we're willing to accept.
                        #
                        # It should be a 64-char hex-ascii representation of
                        # a random 32-byte sequence, you can produce a strong
                        # random key in the correct format like this
                        #
                        # dd if=/dev/random bs=32 count=1 | sha256sum | cut -d' ' -f1
                        #
			"notification-key":	"51b3ee2f06ef2a893cfe901972bd13065d7dbae4cf087b396ee38e7bf78f79a6",

			# Optional: keys whose pushes are untrusted, eg, for a
			# contributor's own git host.  Their events only build
			# in sai-virt VMs, one event to a VM.  One key, or
			# several separated by commas; up to 8 keys in all.
			# See "Trusted and untrusted notifications" in README.md
			#
			# "notification-keys-untrusted": "<key>, <key>",

			# The fleet-wide secret that builders and sai-power
			# daemons must present in the first ws message on
			# their connection, before anything else from them is
			# processed.  sai-server refuses to start without it.
			# Generate it the same way as notification-key and set
			# the same value as "link-key" in every builder's and
			# sai-power's conf.
			#
			"link-key":		"34c8e17b90d2a6f5c1e8430b76af2915e0d4cbf68a27e19dd5b0f3c6e48a71d2",
			# Unix socket sai-server serves its control link for
			# sai-web on.  The link is admin-equivalent, so give it
			# a filesystem path: lws binds it before dropping
			# privileges and gives it the uid:gid from the global
			# conf with mode 0660, so only that user and group can
			# connect.  The user sai-web runs as must be that user
			# or a member of that group.  Set the same path as
			# "sockpath" in sai-web's conf.
			#
			# If unset, the abstract-namespace socket
			# @com.warmcat.sai-websrv is used, which any local user
			# can connect to.
			#
			"sockpath":		"/var/run/sai-websrv",

			# Optional: mail news about fuzzing findings in the
			# repos' pools to this address (lws must have
			# LWS_WITH_EMAIL; the relay is set by the vhost's
			# "lws-smtp-client" options, default 127.0.0.1:25).  The
			# mail only says what and where, the details are for
			# admins in sai-web.  See READMEs/README-findings.md
			#
			# "findings-notify":	"admin@mydomain.com",
			# "findings-from":	"sai@mydomain.com",
			# "findings-url":	"https://mydomain.com/sai/",

			# auth jwk path
			# You can generate a suitable key like this
			#
			# lws-crypto-jwk -t EC -b512 -vP-521 --alg ES512 > mykey.jwk
			#
			"jwt-auth-alg":		"ES512",
			"jwt-auth-jwk-path":	"/etc/sai/web/auth.jwk",

			"jwt-iss":		"com.warmcat",
			"jwt-aud":		"https://mydomain.com/sai",

			# template HTML to use for this vhost.  You'd normally
			# copy this to gitohashi-vhostname.html and modify it
			# to show the content, logos, links, fonts, css etc for
			# your vhost.  It's not served directly but read from
			# the filesystem.  Although it's cached in memory by
			# gitohashi, it checks for changes and reloads if
			# changed automatically.
			#
			# Putting logos etc as svg in css is highly recommended,
			# like fonts these can be transferred once with a loose
			# caching policy.  So in practice they cost very little,
			# and allow the browser to compose the page without
			# delay.
			#
			"html-file":	 "/usr/local/share/gitohashi/templates/gitohashi-example.html",
			#
			# vpath required at start of links into this vhost's
			# gitohashi content for example if an external http
			# server is proxying us, and has been told to direct
			# URLs starting "/git" to us, this should be set to
			# "/git/" so URLs we generate referring to our own pages
			# can work.
			#
			"vpath":	 "/sais/",
			#
			# url mountpoint for the avatar cache
			#
			"avatar-url":	 "/sais/avatar/",
			#
			# libjsgit2 JSON cache... this
			# should not be directly served
			#
			"cache-base":	"/var/cache/libjsongit2",
			#
			# restrict the JSON cache size
			# to 2GB
			#
			"cache-size":   "2000000000",
			#
			# optional flags, b0 = 1 = blog mode
			#
			"flags": 0
			#"blog-repo-name":	"myrepo"
		},
		"avatar-proxy": {
			"remote-base": "https://www.gravatar.com/avatar/",
			#
			# this dir is served via avatar-proxy
			#
			"cache-dir": "/var/cache/libjsongit2"
		},
		#
		# The fleet logs: the log lines of sai-server and every sai
		# daemon, kept by lws's lws-log-ingest plugin, see
		# READMEs/README-logs.md
		#
		"lws-log-ingest": {
			# what sai-web reads: <its database>-logs.sqlite3
			"database":	"/srv/sai/sai-master-logs.sqlite3",
			# the daemons ship their logs with the link key
			"secret":	"34c8e17b90d2a6f5c1e8430b76af2915e0d4cbf68a27e19dd5b0f3c6e48a71d2",
			"own-kind":	"sai-server",
			# sai's daemons always send every line
			"always":	"sai-*",
			"service":	"sai-logs"
			# Optional: how many days to keep, default 14
			# "retention-days":	"14"
		}
		}
		]
		}
	]
}
