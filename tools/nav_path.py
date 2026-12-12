"""Hierarchical A* (HPA*) + Any-Angle Theta* pathfinder over XC3 IDCM collision meshes.

Reads /map/maXXa.idcm and /bdat/prg.bdat directly from an extracted RomFS image
(build/extracted/upd/romfs) using tour_list.Archive. No game data is stored in the repo;
generated waypoint files belong under build/.

Needs Python 3.14 (compression.zstd):

    .venv-py314\\Scripts\\python tools\\nav_path.py build\\extracted\\upd\\romfs \\
        --map ma01a --start x y z --goal x y z --out build\\test\\nav.txt

    .venv-py314\\Scripts\\python tools\\nav_path.py build\\extracted\\upd\\romfs \\
        --triggers 18 x y z --radius 80
"""
import argparse
import heapq
import math
import struct
import sys
from collections import defaultdict, deque
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from tour_list import Archive, murmur3, tables  # noqa: E402

COL_GMK_ID = 0xCE48890E
COL_MAP_ID = 0xF96161CE
COL_X = 0x2814D70C
COL_Y = 0xDD29F651
COL_Z = 0x3DBAC09D
COL_SX = 0xD3D11B9E
COL_SY = 0x2B4D1ECE
COL_SZ = 0xC847AF18
PRG_PLACES = 0xCB74AC0D
MAP_FILE_TABLE = 0x31F6C033


def resolve_map_file(ar, map_spec):
    """Map either a name ('ma01a') or numeric SYS_MapList ID ('18') to '/map/maXXa.idcm'."""
    if not map_spec.isdigit():
        name = map_spec if map_spec.startswith('/map/') else f'/map/{map_spec}'
        return name if name.endswith('.idcm') else name + '.idcm'
    mid = int(map_spec)
    sys_tabs = tables(ar.read('/bdat/sys.bdat'))
    map_list = next(t for t in sys_tabs if t.name in ('SYS_MapList', murmur3('SYS_MapList')))
    rsc_list = next(t for t in sys_tabs if t.name == MAP_FILE_TABLE)
    r = list(map_list.row(mid - map_list.base).values())
    # SYS_MapList col[5] may hold an explicit override ('ma15a'); col[2] indexes RSC_MapFile.
    name = r[5] if isinstance(r[5], str) and r[5] else ''
    if not name and r[2] >= rsc_list.base:
        rr = list(rsc_list.row(r[2] - rsc_list.base).values())
        name = next((v for v in rr if isinstance(v, str) and v.startswith('ma')), '')
    if not name:
        raise ValueError(f'cannot resolve map id {mid} to an .idcm file')
    return f'/map/{name}.idcm'


def load_idcm_region(ar, idcm_path, xmin, xmax, zmin, zmax, ymin=-1e9, ymax=1e9, floor_ny=0.70):
    """Extract (floors, walls) triangle lists from an IDCM mesh within the XZ bounding box.

    Each triangle is ((x0, y0, z0), (x1, y1, z1), (x2, y2, z2), ny).
    IDCM layout (XC3 v0x2713): header u32[32]; batches at hdr[4] (hdr[5] x 12B: u32 strip_off,
    u8 tri_cnt, u8 vpool, u8 npool, u8 flags, u16 unk, u16 mat); vertex pools at hdr[6] (u32 cnt,
    u32 base); normal pools at hdr[8]; vertices at hdr[16] (vec4f); normals at hdr[18] (3 x s16 / 16384).
    Each batch's strip_off stores tri_cnt u16 normal indices followed by (tri_cnt+2) u16 vertex
    indices forming a triangle fan around v[0].
    """
    d = ar.read(idcm_path)
    if d[:4] != b'IDCM':
        raise ValueError(f'{idcm_path}: not an IDCM file')
    hdr = struct.unpack_from('<32I', d, 0)
    b_off, b_cnt = hdr[4], hdr[5]
    vp_off, vp_cnt = hdr[6], hdr[7]
    np_off, np_cnt = hdr[8], hdr[9]
    v_off = hdr[16]
    n_off = hdr[18]
    vpools = [struct.unpack_from('<2I', d, vp_off + i * 8)[1] for i in range(vp_cnt)]
    npools = [struct.unpack_from('<2I', d, np_off + i * 8)[1] for i in range(np_cnt)]

    floors, walls = [], []
    unpack_batch = struct.Struct('<IBBBBHH').unpack_from
    unpack_v3 = struct.Struct('<3f').unpack_from
    unpack_n3 = struct.Struct('<3h').unpack_from

    for bi in range(b_cnt):
        soff, cnt, vp, np_i, _flg, _w8, _mat = unpack_batch(d, b_off + bi * 12)
        if cnt == 0 or vp >= vp_cnt or np_i >= np_cnt:
            continue
        vb = vpools[vp]
        nb = npools[np_i]
        v_start = soff + cnt * 2
        v0_idx = vb + struct.unpack_from('<H', d, v_start)[0]
        p0 = unpack_v3(d, v_off + v0_idx * 16)
        # Fast anchor reject (very few triangles span > 120 m).
        if p0[0] < xmin - 120 or p0[0] > xmax + 120 or p0[2] < zmin - 120 or p0[2] > zmax + 120:
            continue
        vids = struct.unpack_from(f'<{cnt + 2}H', d, v_start)
        nids = struct.unpack_from(f'<{cnt}H', d, soff)
        pts = [p0] + [unpack_v3(d, v_off + (vb + vids[k]) * 16) for k in range(1, cnt + 2)]
        for t in range(cnt):
            a, b, c = pts[0], pts[t + 1], pts[t + 2]
            if max(a[0], b[0], c[0]) < xmin or min(a[0], b[0], c[0]) > xmax:
                continue
            if max(a[2], b[2], c[2]) < zmin or min(a[2], b[2], c[2]) > zmax:
                continue
            if max(a[1], b[1], c[1]) < ymin or min(a[1], b[1], c[1]) > ymax:
                continue
            _nx, ny_s, _nz = unpack_n3(d, n_off + (nb + nids[t]) * 6)
            ny = ny_s / 16384.0
            if ny >= floor_ny:
                floors.append((a, b, c, ny))
            elif abs(ny) < floor_ny:
                walls.append((a, b, c, ny))
    return floors, walls


class NavGrid:
    """2.5D multi-layer walkable heightfield with obstacle clearance and 8-neighbor connectivity."""

    def __init__(self, x0, z0, nx, nz, cell=1.0, step_h=0.65, layer_gap=0.45, clear_cells=1):
        self.x0, self.z0 = x0, z0
        self.nx, self.nz = nx, nz
        self.cell = cell
        self.step_h = step_h
        self.layer_gap = layer_gap
        self.clear_cells = clear_cells
        self.layers = {}    # (gx, gz) -> sorted list of surface y
        self.blocked = set()  # (gx, gz, li)

    def to_cell(self, x, z):
        return int(math.floor((x - self.x0) / self.cell)), int(math.floor((z - self.z0) / self.cell))

    def to_world(self, gx, gz, y):
        return (self.x0 + (gx + 0.5) * self.cell, y, self.z0 + (gz + 0.5) * self.cell)

    def build(self, floors, walls):
        raw_floors = defaultdict(list)
        inv = 1.0 / self.cell
        for a, b, c, _ny in floors:
            ax, ay, az = a
            bx, by, bz = b
            cx, cy, cz = c
            det = (bz - cz) * (ax - cx) + (cx - bx) * (az - cz)
            if abs(det) < 1e-6:
                continue
            inv_det = 1.0 / det
            gx0 = max(0, int(math.floor((min(ax, bx, cx) - self.x0) * inv)))
            gx1 = min(self.nx - 1, int(math.floor((max(ax, bx, cx) - self.x0) * inv)))
            gz0 = max(0, int(math.floor((min(az, bz, cz) - self.z0) * inv)))
            gz1 = min(self.nz - 1, int(math.floor((max(az, bz, cz) - self.z0) * inv)))
            for gz in range(gz0, gz1 + 1):
                pz = self.z0 + (gz + 0.5) * self.cell
                for gx in range(gx0, gx1 + 1):
                    px = self.x0 + (gx + 0.5) * self.cell
                    w0 = ((bz - cz) * (px - cx) + (cx - bx) * (pz - cz)) * inv_det
                    w1 = ((cz - az) * (px - cx) + (ax - cx) * (pz - cz)) * inv_det
                    w2 = 1.0 - w0 - w1
                    if w0 >= -0.05 and w1 >= -0.05 and w2 >= -0.05:
                        raw_floors[(gx, gz)].append(w0 * ay + w1 * by + w2 * cy)

        # Cluster surface heights into distinct vertical layers per cell.
        for key, ys in raw_floors.items():
            ys.sort()
            merged = []
            for y in ys:
                if merged and y - merged[-1] < self.layer_gap:
                    merged[-1] = y
                else:
                    merged.append(y)
            self.layers[key] = merged

        # Collect exact obstacle vertical spans per cell from steep/wall triangles.
        obs = defaultdict(list)
        for a, b, c, _ny in walls:
            ymin = min(a[1], b[1], c[1])
            ymax = max(a[1], b[1], c[1])
            if ymax - ymin < 0.35:
                continue
            ax, ay, az = a
            bx, by, bz = b
            cx, cy, cz = c
            det = (bz - cz) * (ax - cx) + (cx - bx) * (az - cz)
            if abs(det) >= 0.08:
                # Sloped wall: compute exact triangle height at each overlapped cell center.
                inv_det = 1.0 / det
                gx0 = max(0, int(math.floor((min(ax, bx, cx) - self.x0) * inv)))
                gx1 = min(self.nx - 1, int(math.floor((max(ax, bx, cx) - self.x0) * inv)))
                gz0 = max(0, int(math.floor((min(az, bz, cz) - self.z0) * inv)))
                gz1 = min(self.nz - 1, int(math.floor((max(az, bz, cz) - self.z0) * inv)))
                for gz in range(gz0, gz1 + 1):
                    pz = self.z0 + (gz + 0.5) * self.cell
                    for gx in range(gx0, gx1 + 1):
                        px = self.x0 + (gx + 0.5) * self.cell
                        w0 = ((bz - cz) * (px - cx) + (cx - bx) * (pz - cz)) * inv_det
                        w1 = ((cz - az) * (px - cx) + (ax - cx) * (pz - cz)) * inv_det
                        w2 = 1.0 - w0 - w1
                        if w0 >= -0.05 and w1 >= -0.05 and w2 >= -0.05:
                            y = w0 * ay + w1 * by + w2 * cy
                            obs[(gx, gz)].append((y - 0.25, y + 0.25))
            else:
                # Vertical wall: slice triangle vertically along its horizontal span for exact [y_lo, y_hi].
                d01 = (ax - bx) ** 2 + (az - bz) ** 2
                d12 = (bx - cx) ** 2 + (bz - cz) ** 2
                d20 = (cx - ax) ** 2 + (cz - az) ** 2
                if d01 >= d12 and d01 >= d20:
                    p0, p2, p1 = a, b, c
                elif d12 >= d20:
                    p0, p2, p1 = b, c, a
                else:
                    p0, p2, p1 = c, a, b
                dx, dz = p2[0] - p0[0], p2[2] - p0[2]
                hlen = math.hypot(dx, dz)
                if hlen < 1e-4:
                    gx, gz = self.to_cell(p0[0], p0[2])
                    if 0 <= gx < self.nx and 0 <= gz < self.nz:
                        obs[(gx, gz)].append((ymin, ymax))
                else:
                    t1 = ((p1[0] - p0[0]) * dx + (p1[2] - p0[2]) * dz) / (hlen * hlen)
                    t1 = max(0.0, min(1.0, t1))
                    steps = max(1, int(math.ceil(hlen * inv * 2.0)))
                    for s in range(steps + 1):
                        t = s / steps
                        sx = p0[0] + dx * t
                        sz = p0[2] + dz * t
                        y_long = p0[1] + (p2[1] - p0[1]) * t
                        if t <= t1:
                            y_short = p0[1] + (p1[1] - p0[1]) * (t / t1) if t1 > 1e-5 else p1[1]
                        else:
                            y_short = p1[1] + (p2[1] - p1[1]) * ((t - t1) / (1.0 - t1)) if t1 < 1.0 - 1e-5 else p1[1]
                        gx, gz = self.to_cell(sx, sz)
                        if 0 <= gx < self.nx and 0 <= gz < self.nz:
                            obs[(gx, gz)].append((min(y_long, y_short), max(y_long, y_short)))

        # Apply character clearance around walls/boulders.
        r = self.clear_cells
        for (ox, oz), spans in obs.items():
            for dz in range(-r, r + 1):
                for dx in range(-r, r + 1):
                    key = (ox + dx, oz + dz)
                    ys = self.layers.get(key)
                    if not ys:
                        continue
                    for li, y in enumerate(ys):
                        lo, hi = y + 0.55, y + 1.75
                        for sy0, sy1 in spans:
                            if sy1 >= lo and sy0 <= hi:
                                self.blocked.add((key[0], key[1], li))
                                break

    def is_walkable(self, gx, gz, li):
        return (gx, gz, li) not in self.blocked

    def height(self, node):
        return self.layers[(node[0], node[1])][node[2]]

    def find_layer(self, gx, gz, y, max_dy=None):
        ys = self.layers.get((gx, gz))
        if not ys:
            return None
        limit = self.step_h if max_dy is None else max_dy
        best_li, best_d = None, limit + 1e-6
        for li, ly in enumerate(ys):
            if (gx, gz, li) in self.blocked:
                continue
            d = abs(ly - y)
            if d <= best_d:
                best_d, best_li = d, li
        return best_li

    def snap(self, x, y, z, max_r=12):
        """Snap a world point to the nearest walkable cell-layer (falls back to unblocked neighbor)."""
        cx, cz = self.to_cell(x, z)
        best, best_score = None, float('inf')
        for r in range(max_r + 1):
            for dz in range(-r, r + 1):
                for dx in range(-r, r + 1):
                    if r and abs(dx) != r and abs(dz) != r:
                        continue
                    gx, gz = cx + dx, cz + dz
                    ys = self.layers.get((gx, gz))
                    if not ys:
                        continue
                    for li, ly in enumerate(ys):
                        if (gx, gz, li) in self.blocked:
                            continue
                        score = math.hypot(dx * self.cell, dz * self.cell) + abs(ly - y) * 2.0
                        if score < best_score:
                            best_score = score
                            best = (gx, gz, li)
            if best is not None and best_score < (r + 1) * self.cell + 4.0:
                return best
        return best

    def neighbors(self, node, allow_diag=True):
        gx, gz, li = node
        y = self.layers[(gx, gz)][li]
        out = []
        ortho_ok = {}
        for dx, dz in ((1, 0), (-1, 0), (0, 1), (0, -1)):
            nx_, nz_ = gx + dx, gz + dz
            nli = self.find_layer(nx_, nz_, y)
            if nli is not None:
                ortho_ok[(dx, dz)] = nli
                ny = self.layers[(nx_, nz_)][nli]
                out.append(((nx_, nz_, nli), math.sqrt(self.cell * self.cell + (ny - y) ** 2)))
        if allow_diag:
            for dx, dz in ((1, 1), (1, -1), (-1, 1), (-1, -1)):
                if (dx, 0) not in ortho_ok or (0, dz) not in ortho_ok:
                    continue
                nx_, nz_ = gx + dx, gz + dz
                nli = self.find_layer(nx_, nz_, y)
                if nli is not None:
                    ny = self.layers[(nx_, nz_)][nli]
                    out.append(((nx_, nz_, nli), math.sqrt(2.0 * self.cell * self.cell + (ny - y) ** 2)))
        return out

    def line_of_sight(self, a, b):
        """2.5D supercover Bresenham LOS ensuring continuous walkable terrain with step_h & clearance."""
        x0, z0, li0 = a
        x1, z1, li1 = b
        y = self.height(a)
        dx = abs(x1 - x0)
        dz = abs(z1 - z0)
        sx = 1 if x1 > x0 else -1
        sz = 1 if z1 > z0 else -1
        x, z = x0, z0
        err = dx - dz
        while True:
            if x == x1 and z == z1:
                return abs(self.height(b) - y) <= self.step_h
            e2 = 2 * err
            prev_x, prev_z = x, z
            step_x = e2 > -dz
            step_z = e2 < dx
            if step_x:
                err -= dz
                x += sx
            if step_z:
                err += dx
                z += sz
            # Supercover: on diagonal steps check both corner cells so we never graze a boulder.
            if step_x and step_z:
                if self.find_layer(x, prev_z, y) is None or self.find_layer(prev_x, z, y) is None:
                    return False
            nli = self.find_layer(x, z, y)
            if nli is None:
                return False
            y = self.layers[(x, z)][nli]


class HpaGraph:
    """Hierarchical Pathfinding A* (HPA*) cluster-portal macro-graph over a 2.5D NavGrid."""

    def __init__(self, grid, cluster_size=16):
        self.grid = grid
        self.cs = cluster_size
        self.comp = {}          # node -> (cx, cz, comp_id)
        self.portals = []       # list of (node, cluster_key)
        self.adj = defaultdict(list)  # portal_id -> [(other_id, cost)]
        self.cluster_portals = defaultdict(list)  # (cx, cz, comp_id) -> [portal_id]
        self._build()

    def _cluster_of(self, gx, gz):
        return gx // self.cs, gz // self.cs

    def _build(self):
        g = self.grid
        cs = self.cs
        # 1. Label connected components inside each cluster.
        by_cluster = defaultdict(list)
        for (gx, gz), ys in g.layers.items():
            for li in range(len(ys)):
                if g.is_walkable(gx, gz, li):
                    by_cluster[self._cluster_of(gx, gz)].append((gx, gz, li))

        for (cx, cz), nodes in by_cluster.items():
            cid = 0
            for start in nodes:
                if start in self.comp:
                    continue
                key = (cx, cz, cid)
                q = deque([start])
                self.comp[start] = key
                while q:
                    u = q.popleft()
                    for v, _ in g.neighbors(u, allow_diag=False):
                        if self._cluster_of(v[0], v[1]) == (cx, cz) and v not in self.comp:
                            self.comp[v] = key
                            q.append(v)
                cid += 1

        # 2. Discover border transitions between adjacent clusters (East and South edges).
        portal_idx = {}

        def add_portal(node):
            if node in portal_idx:
                return portal_idx[node]
            pid = len(self.portals)
            ck = self.comp[node]
            self.portals.append((node, ck))
            portal_idx[node] = pid
            self.cluster_portals[ck].append(pid)
            return pid

        for (cx, cz) in sorted(by_cluster):
            # East border: gx = (cx+1)*cs - 1 -> gx + 1
            bx = (cx + 1) * cs - 1
            if (cx + 1, cz) in by_cluster:
                runs = defaultdict(list)
                for gz in range(cz * cs, min(g.nz, (cz + 1) * cs)):
                    ys = g.layers.get((bx, gz))
                    if not ys:
                        continue
                    for li, y in enumerate(ys):
                        u = (bx, gz, li)
                        if u not in self.comp:
                            continue
                        nli = g.find_layer(bx + 1, gz, y)
                        if nli is not None and (bx + 1, gz, nli) in self.comp:
                            v = (bx + 1, gz, nli)
                            runs[(self.comp[u], self.comp[v])].append((u, v))
                self._emit_border_portals(runs, add_portal)

            # South border: gz = (cz+1)*cs - 1 -> gz + 1
            bz = (cz + 1) * cs - 1
            if (cx, cz + 1) in by_cluster:
                runs = defaultdict(list)
                for gx in range(cx * cs, min(g.nx, (cx + 1) * cs)):
                    ys = g.layers.get((gx, bz))
                    if not ys:
                        continue
                    for li, y in enumerate(ys):
                        u = (gx, bz, li)
                        if u not in self.comp:
                            continue
                        nli = g.find_layer(gx, bz + 1, y)
                        if nli is not None and (gx, bz + 1, nli) in self.comp:
                            v = (gx, bz + 1, nli)
                            runs[(self.comp[u], self.comp[v])].append((u, v))
                self._emit_border_portals(runs, add_portal)

        # 3. Precompute intra-cluster shortest paths between portals of each component.
        for ck, pids in self.cluster_portals.items():
            if len(pids) < 2:
                continue
            targets = {self.portals[p][0]: p for p in pids}
            for src_pid in pids:
                src_node = self.portals[src_pid][0]
                dists = self._intra_dijkstra(src_node, ck, targets)
                for dst_pid, cost in dists.items():
                    if dst_pid != src_pid:
                        self.adj[src_pid].append((dst_pid, cost))

    def _emit_border_portals(self, runs, add_portal):
        for pairs in runs.values():
            # Split into contiguous border segments; place one portal at each segment midpoint.
            seg = [pairs[0]]
            for p in pairs[1:]:
                prev = seg[-1][0]
                if abs(p[0][0] - prev[0]) + abs(p[0][1] - prev[1]) <= 1:
                    seg.append(p)
                else:
                    u, v = seg[len(seg) // 2]
                    pu, pv = add_portal(u), add_portal(v)
                    self.adj[pu].append((pv, self.grid.cell))
                    self.adj[pv].append((pu, self.grid.cell))
                    seg = [p]
            u, v = seg[len(seg) // 2]
            pu, pv = add_portal(u), add_portal(v)
            self.adj[pu].append((pv, self.grid.cell))
            self.adj[pv].append((pu, self.grid.cell))

    def _intra_dijkstra(self, src, ck, targets):
        g = self.grid
        dist = {src: 0.0}
        pq = [(0.0, src)]
        found = {}
        while pq and len(found) < len(targets):
            d, u = heapq.heappop(pq)
            if d > dist.get(u, float('inf')):
                continue
            if u in targets:
                found[targets[u]] = d
            for v, w in g.neighbors(u):
                if self.comp.get(v) != ck:
                    continue
                nd = d + w
                if nd < dist.get(v, float('inf')):
                    dist[v] = nd
                    heapq.heappush(pq, (nd, v))
        return found

    def find_corridor(self, start, goal):
        """Return set of (cx, cz) clusters along the HPA* optimal macro-path (or None if unreachable)."""
        sk = self.comp.get(start)
        gk = self.comp.get(goal)
        if sk is None or gk is None:
            return None
        if sk == gk:
            return {(sk[0], sk[1])}

        # Temporarily wire start & goal into their own cluster portals.
        start_id, goal_id = -1, -2
        s_targets = {self.portals[p][0]: p for p in self.cluster_portals.get(sk, ())}
        g_targets = {self.portals[p][0]: p for p in self.cluster_portals.get(gk, ())}
        s_edges = self._intra_dijkstra(start, sk, s_targets)
        g_edges = self._intra_dijkstra(goal, gk, g_targets)
        if not s_edges or not g_edges:
            return None

        gx_t, gz_t = goal[0], goal[1]
        gy_t = self.grid.height(goal)

        def h(pid):
            if pid == goal_id:
                return 0.0
            n = start if pid == start_id else self.portals[pid][0]
            return math.sqrt(((n[0] - gx_t) * self.grid.cell) ** 2 + ((n[1] - gz_t) * self.grid.cell) ** 2 +
                             (self.grid.height(n) - gy_t) ** 2)

        g_score = {start_id: 0.0}
        parent = {}
        pq = [(h(start_id), 0.0, start_id)]
        while pq:
            _f, d, u = heapq.heappop(pq)
            if u == goal_id:
                corridor = {(sk[0], sk[1]), (gk[0], gk[1])}
                cur = u
                while cur in parent:
                    cur = parent[cur]
                    if cur >= 0:
                        ck = self.portals[cur][1]
                        corridor.add((ck[0], ck[1]))
                return corridor
            if d > g_score.get(u, float('inf')):
                continue
            if u == start_id:
                nbrs = list(s_edges.items())
            else:
                nbrs = list(self.adj[u])
                if u in g_edges:
                    nbrs.append((goal_id, g_edges[u]))
            for v, w in nbrs:
                nd = d + w
                if nd < g_score.get(v, float('inf')):
                    g_score[v] = nd
                    parent[v] = u
                    heapq.heappush(pq, (nd + h(v), nd, v))
        return None


def theta_star(grid, start, goal, allowed_clusters=None, cluster_size=16):
    """Any-angle Theta* on a 2.5D NavGrid, optionally restricted to an HPA* cluster corridor."""
    if start == goal:
        return [start]

    expanded_clusters = None
    if allowed_clusters is not None:
        expanded_clusters = set()
        for cx, cz in allowed_clusters:
            for dz in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    expanded_clusters.add((cx + dx, cz + dz))

    def dist3(u, v):
        return math.sqrt(((u[0] - v[0]) * grid.cell) ** 2 + ((u[1] - v[1]) * grid.cell) ** 2 +
                         (grid.height(u) - grid.height(v)) ** 2)

    g_score = {start: 0.0}
    parent = {start: start}
    closed = set()
    pq = [(dist3(start, goal), 0.0, start)]

    while pq:
        _f, d, u = heapq.heappop(pq)
        if u in closed:
            continue
        closed.add(u)
        if u == goal:
            path = []
            cur = goal
            while True:
                path.append(cur)
                if cur == parent[cur]:
                    break
                cur = parent[cur]
            path.reverse()
            return path
        pu = parent[u]
        for v, w in grid.neighbors(u):
            if v in closed:
                continue
            if expanded_clusters is not None and (v[0] // cluster_size, v[1] // cluster_size) not in expanded_clusters:
                continue
            # Theta* key step: shortcut directly from parent(u) to v if 2.5D LOS holds.
            if pu != u and grid.line_of_sight(pu, v):
                cand_p = pu
                cand_g = g_score[pu] + dist3(pu, v)
            else:
                cand_p = u
                cand_g = d + w
            if cand_g + 1e-6 < g_score.get(v, float('inf')):
                g_score[v] = cand_g
                parent[v] = cand_p
                heapq.heappush(pq, (cand_g + dist3(v, goal), cand_g, v))
    return None


def list_triggers(ar, map_id, x, y, z, radius):
    """Print nearby gimmicks / story triggers / NPC anchors from /bdat/prg.bdat."""
    tab = next(t for t in tables(ar.read('/bdat/prg.bdat')) if t.name == PRG_PLACES)
    hits = []
    for i in range(tab.nrow):
        r = tab.row(i)
        if r[COL_MAP_ID] != map_id:
            continue
        tx, ty, tz = r[COL_X], r[COL_Y], r[COL_Z]
        d = math.sqrt((tx - x) ** 2 + (ty - y) ** 2 + (tz - z) ** 2)
        if d <= radius:
            hits.append((d, r[COL_GMK_ID], tx, ty, tz, r[COL_SX], r[COL_SY], r[COL_SZ]))
    hits.sort()
    print(f'Found {len(hits)} gimmicks/triggers within {radius} m of ({x:.1f}, {y:.1f}, {z:.1f}) on map {map_id}:')
    for d, gid, tx, ty, tz, sx, sy, sz in hits[:40]:
        print(f'  dist={d:6.2f}m  id=0x{gid:08x}  pos=({tx:8.2f}, {ty:7.2f}, {tz:8.2f})  scale=({sx:.1f},{sy:.1f},{sz:.1f})')


def plan_path(ar, map_spec, start_xyz, goal_xyz, cell=1.0, pad=100.0, clear_cells=1, cluster_size=16):
    idcm = resolve_map_file(ar, map_spec)
    sx, sy, sz = start_xyz
    gx, gy, gz = goal_xyz
    xmin = math.floor(min(sx, gx) - pad)
    xmax = math.ceil(max(sx, gx) + pad)
    zmin = math.floor(min(sz, gz) - pad)
    zmax = math.ceil(max(sz, gz) + pad)
    nx = int(math.ceil((xmax - xmin) / cell)) + 1
    nz = int(math.ceil((zmax - zmin) / cell)) + 1

    floors, walls = load_idcm_region(ar, idcm, xmin, xmax, zmin, zmax,
                                     ymin=min(sy, gy) - 25.0, ymax=max(sy, gy) + 25.0)
    for cc in (clear_cells, 0) if clear_cells > 0 else (0,):
        grid = NavGrid(xmin, zmin, nx, nz, cell=cell, clear_cells=cc)
        grid.build(floors, walls)
        s_node = grid.snap(sx, sy, sz)
        g_node = grid.snap(gx, gy, gz)
        if s_node is None or g_node is None:
            continue
        hpa = HpaGraph(grid, cluster_size=cluster_size)
        corridor = hpa.find_corridor(s_node, g_node)
        if corridor is None:
            path = theta_star(grid, s_node, g_node)
        else:
            path = theta_star(grid, s_node, g_node, allowed_clusters=corridor, cluster_size=cluster_size)
        if path:
            waypoints = [grid.to_world(n[0], n[1], grid.height(n)) for n in path]
            waypoints[-1] = goal_xyz
            return idcm, len(floors), len(walls), len(hpa.portals), waypoints
    raise RuntimeError(f'no walkable path found on {idcm} from {start_xyz} to {goal_xyz}')


def main():
    ap = argparse.ArgumentParser(description='XC3 HPA* + Theta* pathfinder on IDCM collision meshes')
    ap.add_argument('romfs', help='extracted romfs directory containing index.json and romfs.bin')
    ap.add_argument('--map', help='map name (ma01a) or SYS_MapList numeric id (18)')
    ap.add_argument('--start', nargs=3, type=float, metavar=('X', 'Y', 'Z'))
    ap.add_argument('--goal', nargs=3, type=float, metavar=('X', 'Y', 'Z'))
    ap.add_argument('--cell', type=float, default=1.0)
    ap.add_argument('--pad', type=float, default=100.0)
    ap.add_argument('--clear', type=int, default=1, help='obstacle clearance in cells')
    ap.add_argument('--wait', type=int, default=0, help='optional initial WAIT <ticks> line')
    ap.add_argument('--press', default='', help='optional final PRESS <button> line (e.g. A)')
    ap.add_argument('--out', help='write XC3_NAV_PATH waypoint file')
    ap.add_argument('--triggers', nargs=4, metavar=('MAP_ID', 'X', 'Y', 'Z'), help='list prg.bdat triggers near XYZ')
    ap.add_argument('--radius', type=float, default=80.0)
    args = ap.parse_args()

    ar = Archive(args.romfs)
    if args.triggers:
        mid = int(args.triggers[0])
        x, y, z = map(float, args.triggers[1:4])
        list_triggers(ar, mid, x, y, z, args.radius)
        return
    if not (args.map and args.start and args.goal):
        ap.error('--map, --start, and --goal are required unless --triggers is set')

    idcm, nf, nw, np_, wps = plan_path(ar, args.map, tuple(args.start), tuple(args.goal),
                                       cell=args.cell, pad=args.pad, clear_cells=args.clear)
    total = sum(math.dist(wps[i], wps[i + 1]) for i in range(len(wps) - 1))
    print(f'nav_path: {idcm} floors={nf} walls={nw} hpa_portals={np_} waypoints={len(wps)} len={total:.1f}m')
    lines = []
    if args.wait > 0:
        lines.append(f'WAIT {args.wait}')
    for x, y, z in wps[1:] or wps:   # skip the start cell, unless it holds the goal too
        lines.append(f'{x:.2f} {y:.2f} {z:.2f}')
        print(f'  wp: ({x:.2f}, {y:.2f}, {z:.2f})')
    if args.press:
        lines.append(f'PRESS {args.press}')
    if args.out:
        Path(args.out).parent.mkdir(parents=True, exist_ok=True)
        Path(args.out).write_text('\n'.join(lines) + '\n', encoding='ascii')
        print(f'wrote {args.out}')


if __name__ == '__main__':
    main()
