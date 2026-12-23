/* librecraft web portal: the live map, chat niceties.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The map is plain DOM: 128-pixel PNG tiles from /map/tile/Z/X/Y (Z: 2^Z
 * blocks a pixel) placed absolutely and scaled with CSS, player markers on
 * top.  Players and changed tiles arrive over the page's SSE stream: the
 * hidden #feed-players and #feed-map elements receive the events
 * (hx-swap="none") and fire htmx:sseMessage, whose detail is the
 * MessageEvent.  No inline script: the portal's CSP is script-src 'self'.
 */
(function () {
	'use strict';

	/* blocks per screen pixel the zoom buttons step through */
	var SCALES = [0.125, 0.25, 0.5, 1, 2, 4];

	function startMap(map) {
		var config = JSON.parse(document.getElementById('map-config').textContent);
		var tilesLayer = document.getElementById('map-tiles');
		var markerLayer = document.getElementById('map-markers');
		var claimLayer = document.getElementById('map-claims');
		var coords = document.getElementById('map-coords');
		var follow = document.getElementById('map-follow');
		var tileSize = config.tile;
		var maxZoom = config.maxZoom;
		var state = {
			x: config.spawn[0],      /* block at the view's centre */
			z: config.spawn[1],
			scale: 3,                /* index into SCALES */
			players: config.players || [],
			party: [],
			claims: config.claims || [],  /* land claims (0.43) */
			following: '',
			tiles: {},               /* "z/x/y" -> img */
			versions: {},            /* "z/x/y" -> number, bumped when a tile changes */
			epoch: config.epoch || 0
		};

		function bpp() { return SCALES[state.scale]; }

		/* the tile zoom drawn at a scale: never more than one tile pixel per screen pixel */
		function tileZoom() {
			var z = Math.floor(Math.log2(Math.max(bpp(), 1)));
			return Math.min(Math.max(z, 0), maxZoom);
		}

		function toScreen(bx, bz) {
			var w = map.clientWidth, h = map.clientHeight;
			return [w / 2 + (bx - state.x) / bpp(), h / 2 + (bz - state.z) / bpp()];
		}

		function toBlock(sx, sz) {
			var w = map.clientWidth, h = map.clientHeight;
			return [state.x + (sx - w / 2) * bpp(), state.z + (sz - h / 2) * bpp()];
		}

		function tileUrl(z, tx, tz) {
			var key = z + '/' + tx + '/' + tz;
			var v = state.versions[key] || 0;
			return '/map/tile/' + key + '.png?e=' + state.epoch + '&v=' + v;
		}

		function drawTiles() {
			var z = tileZoom();
			var span = tileSize << z;                  /* blocks a tile covers */
			var px = span / bpp();                     /* its size on screen */
			var w = map.clientWidth, h = map.clientHeight;
			var tl = toBlock(0, 0), br = toBlock(w, h);
			var x0 = Math.floor(tl[0] / span), x1 = Math.floor(br[0] / span);
			var z0 = Math.floor(tl[1] / span), z1 = Math.floor(br[1] / span);
			var wanted = {};
			var tx, tz, key, img, pos;

			for (tz = z0; tz <= z1; tz++) {
				for (tx = x0; tx <= x1; tx++) {
					key = z + '/' + tx + '/' + tz;
					wanted[key] = true;
					img = state.tiles[key];
					if (!img) {
						img = document.createElement('img');
						img.alt = '';
						img.decoding = 'async';
						img.addEventListener('error', function () { this.style.visibility = 'hidden'; });
						img.addEventListener('load', function () { this.style.visibility = ''; });
						img.src = tileUrl(z, tx, tz);
						state.tiles[key] = img;
						tilesLayer.appendChild(img);
					}
					pos = toScreen(tx * span, tz * span);
					img.style.left = Math.round(pos[0]) + 'px';
					img.style.top = Math.round(pos[1]) + 'px';
					img.style.width = Math.ceil(px) + 'px';
					img.style.height = Math.ceil(px) + 'px';
				}
			}
			/* tiles out of view (or of another zoom) go */
			Object.keys(state.tiles).forEach(function (k) {
				if (!wanted[k]) {
					state.tiles[k].remove();
					delete state.tiles[k];
				}
			});
		}

		function marker(cls, label) {
			var el = document.createElement('div');
			el.className = 'marker ' + cls;
			el.innerHTML = cls === 'spawn' ? '<div class="dot"></div>' : '<div class="arrow"></div>';
			if (label) {
				var l = document.createElement('div');
				l.className = 'label';
				l.textContent = label;
				el.appendChild(l);
			}
			return el;
		}

		function drawMarkers() {
			var pos;

			markerLayer.textContent = '';
			pos = toScreen(config.spawn[0], config.spawn[1]);
			var spawn = marker('spawn', '');
			spawn.title = 'World spawn';
			spawn.style.left = pos[0] + 'px';
			spawn.style.top = pos[1] + 'px';
			markerLayer.appendChild(spawn);
			state.players.forEach(function (p) {
				var m = marker(p.dead ? 'player dead' : 'player', p.name);
				var arrow = m.querySelector('.arrow');

				pos = toScreen(p.x, p.z);
				m.style.left = pos[0] + 'px';
				m.style.top = pos[1] + 'px';
				/* yaw 0 looks towards -Z (up the map); CSS turns clockwise */
				arrow.style.transform = 'rotate(' + (-p.yaw) + 'deg)';
				m.title = p.name + ' (' + Math.round(p.x) + ', ' + Math.round(p.y) + ', ' + Math.round(p.z) + ')';
				markerLayer.appendChild(m);
			});
			/* the visitor's party (0.72): its markers, and members the list does not show */
			state.party.forEach(function (p) {
				var m;

				if (!p.marker && state.players.some(function (o) { return o.name === p.name; }))
					return;
				m = marker(p.marker ? 'party-mark' : 'player party', p.name);
				pos = toScreen(p.x, p.z);
				m.style.left = pos[0] + 'px';
				m.style.top = pos[1] + 'px';
				m.title = p.name + ' (' + Math.round(p.x) + ', ' + Math.round(p.y) + ', ' + Math.round(p.z) + ')';
				markerLayer.appendChild(m);
			});
		}

		/* land claims (0.43): an outlined box each, labelled when big enough */
		function drawClaims() {
			if (!claimLayer)
				return;
			claimLayer.textContent = '';
			state.claims.forEach(function (c) {
				var a = toScreen(c.x0, c.z0);
				var b = toScreen(c.x1 + 1, c.z1 + 1);
				var el;

				if (b[0] < 0 || b[1] < 0 || a[0] > map.clientWidth || a[1] > map.clientHeight)
					return;
				el = document.createElement('div');
				el.className = 'claim-box' + (c.owner === '' ? ' admin' : '');
				el.style.left = a[0] + 'px';
				el.style.top = a[1] + 'px';
				el.style.width = Math.max(b[0] - a[0], 2) + 'px';
				el.style.height = Math.max(b[1] - a[1], 2) + 'px';
				el.title = '#' + c.id + ' ' + c.name + (c.owner ? ' (' + c.owner + ')' : ' (protected)');
				if (b[0] - a[0] > 60 && b[1] - a[1] > 18) {
					var l = document.createElement('span');
					l.className = 'claim-label';
					l.textContent = c.name;
					el.appendChild(l);
				}
				claimLayer.appendChild(el);
			});
		}

		function draw() {
			drawTiles();
			drawClaims();
			drawMarkers();
		}

		function fillFollow() {
			var keep = follow.value;
			var names = state.players.map(function (p) { return p.name; });

			while (follow.options.length > 1)
				follow.remove(1);
			names.forEach(function (n) {
				var o = document.createElement('option');
				o.value = n;
				o.textContent = n;
				follow.appendChild(o);
			});
			follow.value = names.indexOf(keep) >= 0 ? keep : '';
			state.following = follow.value;
		}

		function centerOnFollowed() {
			var i;

			if (!state.following)
				return;
			for (i = 0; i < state.players.length; i++) {
				if (state.players[i].name === state.following) {
					state.x = state.players[i].x;
					state.z = state.players[i].z;
					return;
				}
			}
		}

		function zoomAt(step, sx, sz) {
			var before = toBlock(sx, sz);
			var after;
			var next = Math.min(Math.max(state.scale + step, 0), SCALES.length - 1);

			if (next === state.scale)
				return;
			state.scale = next;
			after = toBlock(sx, sz);
			/* keep the block under the pointer where it was */
			state.x += before[0] - after[0];
			state.z += before[1] - after[1];
			draw();
		}

		/* dragging */
		var drag = null;
		map.addEventListener('pointerdown', function (e) {
			drag = { x: e.clientX, z: e.clientY, cx: state.x, cz: state.z };
			map.setPointerCapture(e.pointerId);
			map.classList.add('dragging');
			follow.value = '';
			state.following = '';
		});
		map.addEventListener('pointermove', function (e) {
			var r = map.getBoundingClientRect();
			var b = toBlock(e.clientX - r.left, e.clientY - r.top);

			coords.textContent = 'x ' + Math.floor(b[0]) + '  z ' + Math.floor(b[1]);
			if (!drag)
				return;
			state.x = drag.cx - (e.clientX - drag.x) * bpp();
			state.z = drag.cz - (e.clientY - drag.z) * bpp();
			draw();
		});
		function endDrag() {
			drag = null;
			map.classList.remove('dragging');
		}
		map.addEventListener('pointerup', endDrag);
		map.addEventListener('pointercancel', endDrag);
		map.addEventListener('wheel', function (e) {
			var r = map.getBoundingClientRect();

			e.preventDefault();
			zoomAt(e.deltaY < 0 ? -1 : 1, e.clientX - r.left, e.clientY - r.top);
		}, { passive: false });
		map.addEventListener('keydown', function (e) {
			var step = 64 * bpp();

			if (e.key === '+' || e.key === '=') zoomAt(-1, map.clientWidth / 2, map.clientHeight / 2);
			else if (e.key === '-') zoomAt(1, map.clientWidth / 2, map.clientHeight / 2);
			else if (e.key === 'ArrowLeft') state.x -= step;
			else if (e.key === 'ArrowRight') state.x += step;
			else if (e.key === 'ArrowUp') state.z -= step;
			else if (e.key === 'ArrowDown') state.z += step;
			else return;
			e.preventDefault();
			draw();
		});

		document.getElementById('map-zoom-in').addEventListener('click', function () {
			zoomAt(-1, map.clientWidth / 2, map.clientHeight / 2);
		});
		document.getElementById('map-zoom-out').addEventListener('click', function () {
			zoomAt(1, map.clientWidth / 2, map.clientHeight / 2);
		});
		document.getElementById('map-spawn').addEventListener('click', function () {
			follow.value = '';
			state.following = '';
			state.x = config.spawn[0];
			state.z = config.spawn[1];
			draw();
		});
		follow.addEventListener('change', function () {
			state.following = follow.value;
			centerOnFollowed();
			draw();
		});

		/* a click on a name in the player list shows that player */
		document.addEventListener('click', function (e) {
			var b = e.target.closest ? e.target.closest('button.locate') : null;

			if (!b)
				return;
			state.x = parseFloat(b.dataset.x);
			state.z = parseFloat(b.dataset.z);
			if (follow.querySelector('option[value="' + CSS.escape(b.dataset.name) + '"]')) {
				follow.value = b.dataset.name;
				state.following = b.dataset.name;
			}
			draw();
		});

		/* live players */
		var feedPlayers = document.getElementById('feed-players');
		if (feedPlayers) {
			feedPlayers.addEventListener('htmx:sseMessage', function (e) {
				try {
					state.players = JSON.parse(e.detail.data);
				} catch (err) {
					return;
				}
				fillFollow();
				centerOnFollowed();
				draw();
			});
		}

		/* the visitor's own party, every three seconds (0.72); 403 when nobody is signed in: ask no more */
		function pollParty() {
			fetch('/api/party', { credentials: 'same-origin' }).then(function (r) {
				return r.ok ? r.json() : null;
			}).then(function (list) {
				if (!list)
					return;
				state.party = list;
				draw();
				setTimeout(pollParty, 3000);
			}).catch(function () { setTimeout(pollParty, 15000); });
		}
		pollParty();

		/* live claims (0.43) */
		var feedClaims = document.getElementById('feed-claims');
		if (feedClaims) {
			feedClaims.addEventListener('htmx:sseMessage', function (e) {
				try {
					state.claims = JSON.parse(e.detail.data);
				} catch (err) {
					return;
				}
				draw();
			});
		}

		/* changed tiles: reload them, and the zoomed-out tiles above them */
		var feedMap = document.getElementById('feed-map');
		if (feedMap) {
			feedMap.addEventListener('htmx:sseMessage', function (e) {
				var msg;
				try {
					msg = JSON.parse(e.detail.data);
				} catch (err) {
					return;
				}
				if (msg.all) {
					state.epoch = msg.epoch;
					Object.keys(state.tiles).forEach(function (k) {
						var p = k.split('/');
						state.tiles[k].src = tileUrl(+p[0], +p[1], +p[2]);
					});
					return;
				}
				(msg.tiles || []).forEach(function (t) {
					var z;
					for (z = 0; z <= maxZoom; z++) {
						var tx = Math.floor(t[0] / (1 << z)), tz = Math.floor(t[1] / (1 << z));
						var key = z + '/' + tx + '/' + tz;
						state.versions[key] = (state.versions[key] || 0) + 1;
						if (state.tiles[key])
							state.tiles[key].src = tileUrl(z, tx, tz);
					}
				});
			});
		}

		window.addEventListener('resize', draw);
		fillFollow();
		draw();
	}

	/* chat: stay at the bottom, keep it short, clear the box after sending */
	function startChat() {
		var chat = document.getElementById('chat');

		if (!chat)
			return;
		function stick() {
			while (chat.children.length > 300)
				chat.removeChild(chat.firstElementChild);
			chat.scrollTop = chat.scrollHeight;
		}
		chat.addEventListener('htmx:sseMessage', stick);
		stick();
		document.body.addEventListener('htmx:afterRequest', function (e) {
			var form = e.target.closest ? e.target.closest('form.chat-form') : null;

			if (form && e.detail.successful) {
				var text = form.querySelector('input[name="text"]');
				text.value = '';
				text.focus();
			}
		});
	}

	document.addEventListener('DOMContentLoaded', function () {
		var map = document.getElementById('map');

		if (map && document.getElementById('map-config'))
			startMap(map);
		startChat();
	});
})();
