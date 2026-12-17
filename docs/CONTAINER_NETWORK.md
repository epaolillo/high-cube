# Routed container network

Design and implementation plan for a datacenter-wide container address space: every
container gets an IP that is unique across all servers and reachable from any other
server (and from NGINX) through the High Cube VPN. No Docker Swarm, no overlay network,
and no published host ports on servers that are not the access point.

Status: design document. Nothing described here is implemented yet.

Terminology used in this document:

| Term | Meaning |
| --- | --- |
| Panel | The React admin UI (`src/admin/frontend`). |
| Backend | `hc-admin`: HTTP API, SQLite, VPN topology, NGINX renderer, agent hub (`src/admin`). |
| Agent | `hc-agent` plus the root helper `hc-vpn-helper` on every server (`src/agent`). |
| Access server | The server that runs NGINX for a base domain (`base_domains.access_server_id`). |
| Block | The `/24` that one server owns for its containers. |
| Pool | The larger CIDR the blocks are carved from, for example `10.42.0.0/16`. |

---

## 1. Problem

Today every server creates its own `highcube` Docker bridge with the same subnet
(`10.0.2.0/24` by default). Docker assigns container addresses per host, so the same
address exists on several servers and nothing can route between them. Consequences:

- NGINX can use the container IP only for replicas on its own host. A replica on another
server must publish a host port and is reached as `<vpn address>:<host port>`
(`NginxProxy::renderApplicationSite`).
- A container on server A cannot reach a database container on server B unless the
database publishes a host port.
- Container addresses change after a reboot unless they are pinned (see the fixed IP
feature, `highcube_fixed_ips`).

## 2. Idea

Treat every server as a router for the containers behind it, the same model Kubernetes
CNIs use in routed mode:

1. Give each server its own non-overlapping block (`/24`) from one pool.
2. Create the `highcube` bridge of that server with its block.
3. Announce the block to the other nodes as part of the WireGuard `AllowedIPs` of that

   server. `wg-quick` turns every `AllowedIPs` entry into a kernel route, and WireGuard
    uses the same list to pick the peer for each packet (cryptokey routing).
4. Let the host forward packets between `hc-vpn` and the bridge, without NAT.

The VPN never assigns addresses to containers. It only carries packets for prefixes that
each server owns. A container address is just a number inside the block of the server
that runs it, so "which server" is answered by the prefix of the address.

```
                       10.88.0.0/24  (hc-vpn, one address per node)

   Dell Optiplex 3050 (hub)            Intel NUC 11                  Dell Optiplex 7050
   hc-vpn 10.88.0.1                    hc-vpn 10.88.0.2              hc-vpn 10.88.0.4
   NGINX + hc-admin                    hc-agent                      hc-agent
   bridge 10.42.1.1/24                 bridge 10.42.2.1/24           bridge 10.42.4.1/24
      app A   10.42.1.10                  api   10.42.2.15              db    10.42.4.10
      app B   10.42.1.11                  web   10.42.2.16
```

## 3. Address plan

| Item | Default | Notes |
| --- | --- | --- |
| VPN CIDR | `10.88.0.0/24` | Existing (`vpn_cidr`). One address per node. Unchanged. |
| Container pool | `10.42.0.0/16` | New setting `container_pool_cidr`. Empty means the feature is off. |
| Block size | `/24` | Fixed in the first version (`container_block_prefix = 24`). |
| Block of a server | `10.42.<n>.0/24` | `n` is the lowest free index from 1 to 255. Index 0 is reserved. |
| Bridge gateway | `.1` | The host side of the bridge. |
| Container range | `.2` to `.254` | 253 containers per server. |

Rules enforced by the Backend when the pool is saved:

- IPv4 CIDR, prefix between `/8` and `/20`, RFC 1918 range, host bits cleared.
- Must not overlap `vpn_cidr`.
- Must not overlap a subnet that a server already uses for a Docker network or for a host
route. The Agent reports the subnets it sees when it registers (section 7.2) and the
Backend rejects a pool or a block that collides.
- A pool of `/16` gives 255 usable blocks, so up to 255 servers with 253 containers each.

A block is allocated once, stored, and never changes while the server exists. When a
server is deleted its block is released. Allocation lives next to the existing
`allocateAddress` in `src/admin/vpn/vpn_topology.cpp` as `allocateContainerBlock`.

## 4. Packet walk-through

NGINX on the hub talks to `10.42.2.15:3000` (the `api` container on the NUC).

1. Hub kernel routing table has `10.42.2.0/24 dev hc-vpn` (from the NUC peer's

   `AllowedIPs`). The source address is `10.88.0.1`.
2. WireGuard on the hub finds the NUC peer whose `AllowedIPs` contains the destination,

   encrypts the packet and sends it to the NUC endpoint.
3. The NUC decrypts it. The source `10.88.0.1` is inside the hub peer's `AllowedIPs`, so

   it is accepted.
4. The NUC kernel routes `10.42.2.15` to its bridge (`10.42.2.0/24 dev hcbr0`). The

   forward rules in `DOCKER-USER` accept `hc-vpn -> hcbr0`.
5. The container answers to `10.88.0.1`. Its gateway is the NUC, and the NUC routes

   `10.88.0.0/24` to `hc-vpn`. The return packet is part of an existing connection, so no
    NAT applies.

Container to container, `api` (`10.42.2.15`) to `db` (`10.42.4.10`):

1. The NUC has no block route for `10.42.4.0/24`, but its hub peer lists the whole pool in

   `AllowedIPs`, so the route is `10.42.0.0/16 dev hc-vpn` and the packet goes to the hub.
    The more specific local route (`10.42.2.0/24 dev hcbr0`) still wins for local traffic.
2. The hub receives it from the NUC peer (source `10.42.2.15` is inside the NUC peer's

   `AllowedIPs`), forwards it (`-i hc-vpn -o hc-vpn ACCEPT` already exists on the hub) and
    sends it to the Optiplex 7050 peer, whose `AllowedIPs` contains `10.42.4.0/24`.
3. The Optiplex 7050 delivers it to its bridge. The database sees the real source

   `10.42.2.15` because the container-initiated NAT is skipped for pool destinations
    (section 7.3).

## 5. Data model

### 5.1 Migration `migrations/026_server_container_subnet.sql`

```sql
-- Block of the container pool owned by each server. Empty while the feature is off.
ALTER TABLE servers ADD COLUMN container_subnet TEXT NOT NULL DEFAULT '';
CREATE UNIQUE INDEX IF NOT EXISTS idx_servers_container_subnet
  ON servers(container_subnet) WHERE container_subnet <> '';
```

`ALTER TABLE ... ADD COLUMN` cannot carry a `UNIQUE` constraint in SQLite, hence the
separate partial index.

### 5.2 Settings

| Key | Default | Meaning |
| --- | --- | --- |
| `container_pool_cidr` | `""` | Pool. Empty keeps the legacy behavior. |
| `container_block_prefix` | `24` | Block size. Read-only in the first version. |
| `container_bridge_name` | `hcbr0` | Linux bridge name (max 15 characters). |
| `container_mtu` | `1380` | MTU of the bridge and of the containers. |
| `vpn_devices_reach_containers` | `0` | Notebooks may route the pool through the VPN. |
| `highcube_fixed_ips` | `1` | Existing. Forced on while a pool is configured. |
| `highcube_subnet` | `10.0.2.0/24` | Existing. Legacy: only used while the pool is empty. |

### 5.3 Domain model

`Server` (`src/admin/domain/models.hpp`) gets `std::string containerSubnet`.
`Repositories` reads and writes it with the other server columns. `VpnNode` gets a
transient `containerSubnet` that `makeTopology` copies from the server row (devices have
none).

## 6. Backend (`hc-admin`)

### 6.1 Allocation and lifecycle

New helper in `src/admin/vpn/vpn_topology.{hpp,cpp}`:

```cpp
// Lowest free block of `pool` with prefix `blockPrefix` (index 0 is skipped).
// Throws when the pool is full.
std::string allocateContainerBlock(const Subnet& pool, int blockPrefix,
                                   const std::vector<std::string>& usedBlocks);
```

Owner: a new `ContainerNetworkService` (`src/admin/services/container_network_service.*`),
created in `AppContext` next to `VpnService`.

| Event | Action |
| --- | --- |
| Pool saved in Settings | Validate, store, allocate blocks for every server that has none, `pushNetwork()` to every connected agent, `VpnService::pushAll()`. |
| Agent registers (`AgentHub`, before `reconcileServer`) | `ensureBlock(serverId)` then send `SET_CONTAINER_NETWORK`. This must precede `RECONCILE_REPLICAS` and any deploy. |
| Server created or joins the VPN | `ensureBlock(serverId)`, then `pushAll()`. |
| Server deleted | Release the block, `pushAll()`. |
| Pool cleared | Stop announcing blocks. Containers keep their addresses (section 10.4). |

### 6.2 VPN topology

`Topology` receives the pool CIDR (empty when the feature is off). Changes in
`Topology::renderConfig` (`vpn_topology.cpp`):

| Viewer | Peer | `AllowedIPs` today | `AllowedIPs` with a pool |
| --- | --- | --- | --- |
| Hub | Member server | `<address>/32` | `<address>/32, <member block>` |
| Hub | Device | `<address>/32` | `<address>/32` |
| Member server | Hub | `<vpn cidr>` | `<vpn cidr>, <pool>` |
| Device | Hub | `<vpn cidr>` | `<vpn cidr>` or `<vpn cidr>, <pool>` when `vpn_devices_reach_containers = 1` |

The member lists the whole pool (not each remote block) so adding a server never forces a
config change on the others. Its own block does not conflict: the bridge route is more
specific than `<pool>` and wins.

Whitelist check: `hc-vpn-helper apply` only lets
`[][A-Za-z0-9.:/+=, -]*` through for `AllowedIPs`, so comma separated CIDRs already pass.

`applyJson` (`vpn_service.cpp`) gains the fields the Agent needs to program the host:

```json
{
  "enabled": true,
  "interface": "hc-vpn",
  "listenPort": 51822,
  "forward": true,
  "conf": "...",
  "containers": {
    "subnet": "10.42.2.0/24",
    "pool": "10.42.0.0/16",
    "bridge": "hcbr0",
    "mtu": 1380
  }
}
```

`forward` stays true only for the hub, as today. The members route between `hc-vpn` and the
bridge through the helper `containers` action (section 7.3), not through `PostUp` lines.
This matters: `forward` changes the `[Interface]` section of the generated config, and a
different `[Interface]` makes the helper run `wg-quick down` and `up` (the tunnel drops for a
few seconds). Keeping it unchanged means that adding blocks only changes `[Peer]` sections,
which the helper applies live with `wg syncconf` and no interruption.

### 6.3 Protocol (`proto/highcube.proto`)

```proto
// Admin -> Agent
SET_CONTAINER_NETWORK = 19;
// Agent -> Admin
CONTAINER_NETWORK_RESULT = 117;

// Desired highcube Docker network of this server.
message SetContainerNetwork {
  string correlation_id = 1;
  string subnet = 2;        // block of this server, for example 10.42.2.0/24
  string pool = 3;          // whole pool, for example 10.42.0.0/16
  string bridge = 4;        // Linux bridge name
  int32 mtu = 5;
  bool rebuild = 6;         // re-address running containers when the subnet differs
}

message ContainerNetworkResult {
  string correlation_id = 1;
  bool ok = 2;
  string subnet = 3;        // subnet the network has after the call
  int32 moved = 4;          // containers re-addressed
  string error = 5;
}
```

Existing fields stay. `DeployReplica.network_subnet` is now filled with the block of the
target server, not with the global `highcube_subnet`. `ContainerStatus.container_ip`
(already handled by `DeploymentService::onContainerStatus`) is how the Agent reports
new addresses after a rebuild.

### 6.4 NGINX renderer (`src/admin/proxy/nginx_proxy.cpp`)

Today a replica on a server other than the access server must have `hostPort` and is
reached as `<vpn address>:<hostPort>`. New order of preference in
`renderApplicationSite`:

1. The replica has a `containerIp` and its server is reachable for container traffic:

   `server <containerIp>:<portsExposes>;`
2. Otherwise the existing fallback: `<backendAddress>:<hostPort>` when `hostPort` is set.
3. Otherwise the replica is skipped.

"Reachable for container traffic" means one of:

- the replica runs on the access server itself (local bridge), or
- the pool is configured, the replica's server has a block, the server is **ready**
(its live `highcube` network subnet equals its block, see section 7.2), the hc-admin
host is a member of the VPN, and `VpnService::routingAddress(serverId)` is non-empty
(interface up and a fresh handshake with the hub).

The ready condition is what protects a datacenter that is being migrated: a server that
still runs its legacy network keeps handing out legacy addresses, and those must never be
written into an upstream of another server because no route announces them.

Implementation: add `setContainerRouteProbe(std::function<bool(int64_t)>)` to
`NginxProxy`, wired in `src/admin/main.cpp` next to `setAddressResolver`. The existing
`VpnService::refreshRouting` already re-renders the sites of a server when its
routability flips, so a VPN outage falls back to host ports automatically and returns to
container IPs when the tunnel recovers.

Result: a web application on a remote server no longer needs a published host port for
HTTP. Ports that must be public in the network sense (SMTP, game servers, UDP) are still
published explicitly.

### 6.5 Deployment and fixed IPs (`src/admin/agents/agent_hub.cpp`)

- `deployReplica`: `order.set_network_subnet(server.containerSubnet)` when the pool is on,
otherwise the legacy `highcube_subnet`. `fixed_ip` is forced to true.
- `applyFixedContainerIps` and `restartReplica` use the same per-server value.
- `RECONCILE_REPLICAS` is sent only after the agent answered `SET_CONTAINER_NETWORK`.

### 6.6 API

| Method and path | Role | Purpose |
| --- | --- | --- |
| `GET /api/settings/network` | admin | Now also returns `containerPool`, `containerMtu`, `devicesReachContainers`. |
| `PATCH /api/settings/network` | admin | Accepts `containerPool` (empty disables), `containerMtu`, `devicesReachContainers`. Replaces the single global `highcubeSubnet` once a pool is set. |
| `GET /api/servers` and `GET /api/servers/:id` | any | Adds `containerSubnet`. |
| `GET /api/applications/:id` replicas | any | Replica already carries `containerIp`. Adds `privateEndpoint` (`<ip>:<portsExposes>`) for display. |
| `POST /api/servers/:id/container-network/rebuild` | admin | Migration of an existing server (section 10). |

Every mutation is written to the activity log (`activity_service.cpp`), for example
`settings.updateNetwork` and `server.containerNetworkRebuild`.

## 7. Agent (`hc-agent`)

### 7.1 Network lifecycle (`src/agent/runtime/docker_runtime.cpp`)

The agent still does not create the network at startup. The first
`SET_CONTAINER_NETWORK` (or a deploy that carries `network_subnet`) creates it.

`ensureNetwork(subnet)` is extended to:

```
docker network create --attachable \
  --subnet 10.42.2.0/24 --gateway 10.42.2.1 \
  --opt com.docker.network.bridge.name=hcbr0 \
  --opt com.docker.network.driver.mtu=1380 \
  highcube
```

Why:

- A fixed bridge name (`hcbr0`) makes firewall rules stable and scriptable. Without it the
name is `br-<12 hex>` and changes whenever the network is recreated.
- MTU 1380: WireGuard uses 1420 (`hc-vpn` default) and adds its own overhead from the
outer path. A smaller bridge MTU avoids fragmentation and black holes for large
packets (database dumps, uploads).

New `reconcileNetwork(request)`:

1. `docker network inspect highcube`. If it does not exist, create it with the requested

   subnet and report `moved = 0`.
2. If its subnet equals the request, report ok.
3. If it differs and `rebuild` is false, report an error (never destroy a live network by

   surprise).
4. If it differs and `rebuild` is true (section 10): under `networkMutex_`
   - snapshot every container on the network: name, aliases;
   - `docker network disconnect -f highcube <container>` for each;
   - `docker network rm highcube`, then create it with the new subnet;
   - for each container, pick a free address with `allocateHighcubeIp` and
   `docker network connect --ip <new> --alias <alias> highcube <container>`
   (the same connect path `pinContainer` uses today, which keeps `IPAMConfig` so the
   address survives restarts and host reboots);
   - send a `ContainerStatus` for each replica with the new `container_ip` so the Backend
   updates `replicas.container_ip` and re-renders NGINX;
   - answer with `CONTAINER_NETWORK_RESULT`.

Handled on a detached thread in `ws_client.cpp`, like `PIN_CONTAINER_IPS`.

Before creating a network the agent also checks that the subnet does not overlap an
existing Docker network or a host route (`docker network ls` plus `ip -4 route`) and
returns a descriptive error instead of letting Docker fail late.

### 7.2 Registration

`REGISTER` already carries host information. Add the list of IPv4 subnets in use on the
host (Docker networks and non-default host routes) so the Backend can reject a pool or a
block that collides before it is applied. It also reports the current subnet of the
`highcube` network (empty when it does not exist). The Backend marks a server **ready** only
when that subnet equals the block of the server, and refreshes the flag from every
`CONTAINER_NETWORK_RESULT`. Until then the server keeps the legacy behavior (host ports for
remote replicas, no `PIN_CONTAINER_IPS`, legacy `network_subnet` in deploy orders), so
setting the pool never changes anything on a server that has not been rebuilt.

### 7.3 Host routing: `hc-vpn-helper`

All root work already goes through `/usr/local/sbin/hc-vpn-helper` (installed from
`kAgentSetupTemplate` in `src/admin/vpn/device_script.cpp`, called by
`src/agent/vpn/vpn_manager.cpp`). The agent never receives more privileges than the
helper's fixed actions.

New action, called by `apply` and by `heal`:

```
hc-vpn-helper containers <iface> <bridge> <local block> <pool> <mtu>
```

Arguments are validated with strict regexes before any command runs
(`^[a-z0-9-]{1,15}$` for names, dotted-quad CIDR for networks). It makes sure, in an
idempotent way (`-C` check, then `-I` insert):

| Rule | Why |
| --- | --- |
| `sysctl net.ipv4.ip_forward=1` | The host routes between `hc-vpn` and the bridge. |
| `iptables -t nat -I POSTROUTING 1 -s <block> -d <pool> -j RETURN` | Docker adds `MASQUERADE` for traffic leaving the bridge. Without this exception the destination database would see the host address instead of the container. Internet traffic still gets NAT because only pool destinations are excluded. |
| `iptables -I DOCKER-USER -i <iface> -o <bridge> -j ACCEPT` | Docker sets `FORWARD` to DROP, and newer Docker releases also drop routed traffic to unpublished container ports. `DOCKER-USER` is evaluated first, so the accept lets the VPN reach the containers. |
| `iptables -I DOCKER-USER -i <bridge> -o <iface> -j ACCEPT` | Container to VPN direction. |
| `iptables -t mangle -A FORWARD -o <iface> -p tcp --tcp-flags SYN,RST SYN -j TCPMSS --clamp-mss-to-pmtu` | Avoids PMTU problems for TCP across the tunnel. |
| If `ufw` is active: `ufw route allow in on <iface> out on <bridge>` and the reverse | ufw forwards nothing by default. |

Rules are re-applied by `heal` (the Agent already runs it about every 30 seconds), which
also repairs them after a Docker restart or a firewall reload, the same way the hub's
forwarding rule is repaired today (`ensure_forwarding`). Boot order is handled by the same
loop: if `DOCKER-USER` does not exist yet, the action returns without error and the next
heal retries.

Version gate: the helper reports `check` -> `ok` as today and a new `version` action
(`2`). When the Backend needs `containers` and the helper is older, the Agent reports the
existing "run the server setup command again" error in the VPN status, and the Panel
shows it.

### 7.4 What does not change

- `docker run --ip` for new containers and `pinContainer` for existing ones (fixed IPs).
- Network aliases (`hc-<applicationId>`): they keep working inside one server.
- The hub forwarding rule `-i hc-vpn -o hc-vpn ACCEPT`.

## 8. Panel (React admin)

All strings go through `src/admin/frontend/src/i18n.ts` (English and Spanish).

| Screen | Change |
| --- | --- |
| Settings, network card (`SettingsSector.tsx`, admin only) | Replace the single "Container subnet" readout by "Container pool" (CIDR input, empty means off), MTU, and a switch "Devices can reach containers". Fixed IPs shown locked on while a pool is set. Validation messages for overlap and size. |
| Server detail (`ServerDetailPage.tsx`) | Show "Container block" (`10.42.2.0/24`), how many addresses are in use (for example 12/253), and the VPN helper status for the container rules. |
| VPN map | Tooltip of a server node lists its block. |
| Application detail, replica list | New "Private address" column: `10.42.4.10:5432` with a copy button. This is the value users put in `POSTGRES_HOST` and `POSTGRES_PORT`. |
| Servers list | Warning chip when the server has no block yet or when the container rules are missing. |
| Activity | Labels for `settings.updateNetwork` and `server.containerNetworkRebuild`. |

## 9. Using it from an application

Example: `api` runs on the NUC, PostgreSQL runs on the Optiplex 7050 as an application
with a fixed address.

Environment of `api`:

```
POSTGRES_HOST=10.42.4.10
POSTGRES_PORT=5432
```

Rules of thumb:

- Use the address of the **container** and the **container port**. No host port is
published and none is needed.
- Use the address shown as "Private address" in the Panel. It does not change after
restarts or reboots because fixed IPs are mandatory with a pool.
- Docker name resolution (`hc-5`) still works only for containers on the same server. Do
not use it across servers.
- PostgreSQL authentication must allow the source networks:
  ```
  # pg_hba.conf
  host  all  all  10.42.0.0/16  scram-sha-256   # containers on any server
  host  all  all  10.88.0.0/24  scram-sha-256   # VPN nodes, including NGINX on the hub
  ```

  Containers appear with their real address (`10.42.2.15`); NGINX and host processes
  appear with the node address on `hc-vpn`.

## 10. Rollout and migration

The feature is off while `container_pool_cidr` is empty, so nothing changes until an admin
opts in.

### 10.1 New installation

1. Create servers and join them to the VPN.
2. Set the pool in Settings. Blocks are allocated, each Agent creates `highcube` with its

   block, and the VPN configs are pushed.
3. Deploy applications as usual.

### 10.2 Existing installation (for example `10.0.2.0/24` on every server)

Per server, from the Panel:

1. Update `hc-admin` and `hc-agent`, and run the server setup command again so the helper

   gets the `containers` action.
2. Set the pool and wait for the blocks to appear.
3. `Rebuild container network` on one server at a time. The Agent runs `reconcileNetwork`

   with `rebuild = true`.

During step 3:

- Running containers are disconnected from `highcube` and connected again with a new
address. Expect a few seconds of broken container to container traffic on that server.
Published ports (`-p`) are not affected.
- The Backend updates `replicas.container_ip` from the `ContainerStatus` messages and
re-renders every NGINX site that references them.
- Anything that stored an old container IP by hand (environment variables with IPs,
database client configs) must be updated. Applications that use the alias
(`hc-<applicationId>`) on the same server are unaffected.
- Do servers in this order: servers without databases first, then database servers.
After each database server, redeploy or restart its consumers if they cache the old
address.

### 10.3 Suggested phases

| Phase | Content | Can ship alone |
| --- | --- | --- |
| 0 | Migration 026, settings, proto messages, `allocateContainerBlock`, unit tests. Feature flag off. | Yes |
| 1 | Block allocation, `SET_CONTAINER_NETWORK`, network creation on new servers. | Yes |
| 2 | VPN `AllowedIPs` with blocks and pool, helper `containers` action (`forward` stays hub-only). | Needs 1 |
| 3 | NGINX uses container IPs for remote replicas, with host port fallback. | Needs 2 |
| 4 | Rebuild flow for existing servers. | Needs 1 |
| 5 | Panel polish, device access to the pool, optional cross-server hostnames (below). | Needs 3 |

### 10.4 Turning it off

Clearing the pool stops announcing blocks and NGINX goes back to host ports for remote
replicas. Containers keep the addresses they have (the network is not rebuilt), so
nothing running breaks.

To go back to a legacy subnet on a server that was already rebuilt, run the rebuild again
with the legacy `highcube_subnet` as target. It is the same flow as the forward
migration (same blip, same NGINX re-render), so a rollback has the same cost as the
migration.

## 11. Impact on a running datacenter

This section assumes the current production layout: a control plane (Dell Optiplex 3050,
`10.88.0.1`, hub, `hc-admin`, NGINX, about 20 local replicas including MySQL `hc-5` and
`sectc-api` `hc-18`), plus the Intel NUC (`10.88.0.2`) and the Dell Optiplex 7050
(`10.88.0.4`) as members, and notebooks enrolled as VPN devices.

### 11.1 Impact per step

| Step | What happens | User-visible impact |
| --- | --- | --- |
| Back up SQLite and NGINX sites | Copy `data/highcube.db` and `nginx-sites/`. | None. |
| Run migration 026 | One nullable-by-default column and a partial index. | None. Additive, old binaries ignore the column. |
| Restart `hc-admin` with the new build | Panel unavailable for a few seconds. Docker keeps running every container, NGINX keeps serving the files already generated. Agents reconnect and the Backend reconciles. | Panel only. |
| Restart `hc-agent` on a server | Reconnects and reconciles. Containers are owned by Docker and are not restarted. | None for traffic. Metrics gap of a few seconds. |
| Re-run the server setup command | Replaces `/usr/local/sbin/hc-vpn-helper`. The sudoers rule and the WireGuard interface are untouched. | None. |
| Mixed versions | An old agent ignores `SET_CONTAINER_NETWORK` (unknown message kinds fall in the `default:` branch of `ws_client.cpp`), so the server simply never becomes ready and stays on legacy behavior. New proto fields are additive. | None. |
| Set the pool | Blocks are allocated and stored. The Backend pushes new VPN configs. Only `[Peer]` sections change, so the helper applies them with `wg syncconf` and the tunnel does not restart. Servers on a legacy network are not ready and keep working exactly as before. | None expected. Watch the VPN map for a link that does not recover within about one keepalive (25 s). |
| Network created on a server without containers | New `hcbr0` bridge, host rules installed. | None. |
| Rebuild of a server that runs containers | See 11.2. | Short outage of that server's containers. |
| Turn on fixed IPs in a legacy server (feature from the previous change, not deployed yet) | Each container is disconnected and reconnected once with its current address. | A blip per container, about one second. |

Order matters when the fixed IP feature is not deployed yet: it must ship before or
together with this change. When a pool is set, skip `PIN_CONTAINER_IPS` on servers that are
not ready (section 7.2), otherwise a server gets one blip to pin its addresses and a second
blip to rebuild its network. The rebuild already pins every address it assigns.

### 11.2 The rebuild of a server that has containers

The Agent disconnects every container from `highcube`, deletes the network, creates it
again with the block and reconnects each container with a new address.

- **Duration.** Estimated at 0.5 to 1.5 seconds per container, sequential, inside one lock
(measure it on the NUC first). A server with 20 replicas should be expected to take
20 to 40 seconds. Containers keep
running the whole time. Only network connectivity on `highcube` is interrupted, and each
container comes back at its own pace.
- **NGINX on the control plane.** While the rebuild runs on the control plane, upstreams
still contain the old addresses. Requests for the apps of that server return 502 until the
Backend has stored the new addresses and reloaded NGINX. The Backend must re-render once,
after the last container of the batch has reported, not once per container, so that
there is one reload and the window is close to the rebuild duration.
- **Published ports keep their number.** Anything exposed with `-p` (for example MySQL on
`3307`, SMTP proxy) keeps its host port, but connections already established through it
are reset because the container address behind it changes.
- **Established connections drop.** Every TCP connection that crosses `highcube` on that
server is reset. Applications must reconnect. Well-behaved database pools do.
- **Aliases survive.** `hc-<applicationId>` is re-created with the connect call, so
consumers on the same server that use the alias need no change. Those that stored an IP
must be updated.

Specific risk in this datacenter: `sectc-api` (app 18) connects to MySQL `hc-5` through the
alias and the running container still has the old reconnect logic that leaked sockets until
MySQL answered `Too many connections` (the fix is already pushed to the `sectc-api`
repository, but the running image has not been rebuilt). Rebuilding the control plane
network resets that connection and starts exactly the reconnect loop that caused the
incident. Before the rebuild: redeploy `sectc-api` from the fixed source, or be ready to
restart it right after, and watch `Threads_connected` in MySQL.

Recommendation for the rebuild window:

1. Choose a low-traffic window. Announce 5 minutes of possible 502s.
2. Rebuild members first (NUC, Optiplex 7050), then the control plane last.
3. On each server rebuild and verify before the next one (section 13).
4. After the control plane, restart consumers that hold long-lived database connections.

### 11.3 Impact once it is running

| Area | Change |
| --- | --- |
| Traffic path of public requests | Unchanged for replicas on the control plane. For remote replicas, NGINX uses the container address through the tunnel instead of `<vpn address>:<host port>`. Same hub-to-member path, same encryption, no extra hop. |
| Container to container across servers | New. Goes member to hub to member, so it costs one extra WireGuard hop through the hub and about 8% more packets because the MTU is 1380 instead of 1500. On a LAN that is under 1 ms. If a server sits at another site, every query round trip includes the hub's latency. Keep chatty pairs (application plus database) on the same server. |
| Hub capacity | The hub carries all inter-server container traffic. Large transfers (backups, dumps) between members all pass through the Optiplex 3050 and are limited by its WireGuard throughput, which must be measured (for example with `iperf3` between two members) before moving heavy traffic. Watch hub CPU and `hc-vpn` RX/TX in the panel. |
| Single point of failure | The hub was already required for NGINX to reach remote replicas. It now also carries container to container traffic that previously had to go through published ports (and so through the same hub). No new dependency on the hub for traffic that works today. |
| Host ports | Remote web applications no longer need to publish a host port for HTTP. Ports can be freed in a later cleanup, once the new path has been verified, to avoid downtime. |
| Container addresses after reboot | Stay the same (pinned). This removes the reboot incident where nginx upstreams pointed at stale addresses and one site served another. |
| Firewall surface | Every container becomes reachable from every VPN node on all ports. In this datacenter MySQL `hc-5` (root over TCP) and the other private services become reachable from the NUC, the Optiplex 7050 and, if enabled, notebooks. Keep `vpn_devices_reach_containers` off and review database users and `bind` settings before turning the feature on. |
| Corporate VPN on notebooks | If devices are allowed to reach the pool, `10.42.0.0/16` is installed as a more specific route than the `10.0.0.0/8` that a corporate client such as FortiClient pushes. It shadows any corporate host in that range. Pick a pool that does not exist in the networks you connect to, and check `ip route` on the notebooks. |
| CPU and memory | Negligible on the hosts. WireGuard encryption on the hub scales with the traffic described above. |
| Disk | Migration adds one column and one index. |

### 11.4 What can go wrong and how it is contained

| Risk | Containment |
| --- | --- |
| A server hands out legacy addresses that another server tries to route | The ready flag (section 7.2). Only servers whose live network equals their block are used with container addresses. |
| Duplicate or overlapping blocks | Unique index on `servers.container_subnet` and overlap checks against existing Docker networks and host routes before any change. |
| Rebuild fails halfway | The Agent snapshots names, aliases and addresses first and, on error, recreates the network with the previous subnet and reconnects every container it disconnected before reporting the failure. The Panel shows the error and the server stays not ready. |
| Rules missing after Docker or firewall reload | `heal` re-applies them in about 30 seconds. Until then cross-server container traffic fails and NGINX falls back to host ports. |
| Tunnel drops for a server | `routingAddress` empties, the sites are re-rendered with host ports or without that replica, and they come back when the handshake is fresh. |
| Configuration push restarts the tunnel | Avoided by keeping `forward` hub-only (section 6.2). Verify with `wg show` that the handshake time does not reset after setting the pool. |
| Rollback needed | Clear the pool for an immediate return of NGINX to host ports with no container changes (10.4), or rebuild with the legacy subnet for a full return. |

### 11.5 Pre-flight checklist

1. Back up the database and the generated sites:
   ```bash
    cp data/highcube.db data/highcube.db.pre-container-network
    cp -a nginx-sites /tmp/nginx-sites.pre-container-network
   ```
2. Record the current state per server for comparison:
   ```bash
    docker network inspect highcube --format '{{range .IPAM.Config}}{{.Subnet}} {{.Gateway}}{{end}}'
    docker ps --format '{{.Names}}' | while read -r n; do
      docker inspect "$n" --format '{{.Name}} {{(index .NetworkSettings.Networks "highcube").IPAddress}}'
    done
   ```
3. Confirm every server shows the VPN as up with a fresh handshake before starting.
4. Confirm the chosen pool does not appear in `ip -4 route` on any server or notebook.
5. Confirm applications with long-lived connections (MySQL consumers, `sectc-api`) are on

   builds that reconnect cleanly.
6. Confirm Docker version on each server and that `DOCKER-USER` exists

   (`sudo iptables -S DOCKER-USER`).
7. Pick the window and the server order from section 11.2.

## 12. Security

- **Flat network.** Every container becomes reachable from every VPN node on all ports.
The host firewall rules above are intentionally permissive (`ACCEPT` in both
directions). Databases must keep authentication enabled and should not trust the whole
pool unless that is what you want (use narrower `pg_hba` entries).
- **Devices.** Notebooks get the pool only when `vpn_devices_reach_containers` is on. It
is off by default because a stolen device then reaches every container.
- **Helper hardening.** New helper action takes only validated CIDRs and names. It cannot
run arbitrary iptables arguments, and the sudoers rule still allows only the helper.
- **Source addresses.** No NAT between blocks means logs and `pg_stat_activity` show the
real container address. Do not rely on that address as authentication.
- **Optional hardening.** Add an egress allow-list in `DOCKER-USER` (for example only
`tcp/5432` to database blocks) in a later iteration.

## 13. Failure modes

| Situation | Behavior |
| --- | --- |
| Hub down | Members cannot reach each other's containers (all inter-server traffic goes through the hub). NGINX runs next to `hc-admin`, normally on the hub, so it is down too. |
| Member tunnel down | `routingAddress` becomes empty for that server, the sites are re-rendered with the host port fallback or without that replica. Local replicas keep working. |
| Docker restarted on a server | `heal` restores `DOCKER-USER` and NAT rules within about 30 seconds. Addresses survive because they are pinned. |
| Host rebooted | Containers return with their pinned addresses. The block route exists once Docker recreates the bridge. |
| Pool or block overlaps an existing network | The Agent refuses to create or rebuild the network and reports the conflicting subnet. |
| Two servers announce the same block | Prevented by the unique index on `servers.container_subnet`. |
| Helper too old | The Panel shows "run the server setup command again". The network is not announced for that server until it is updated. |
| Pool exhausted (255 blocks) | The Backend refuses to add a server to the VPN until the pool is enlarged. |

## 14. Validation checklist

On any server with a block:

```bash
docker network inspect highcube --format '{{range .IPAM.Config}}{{.Subnet}} {{.Gateway}}{{end}}'
ip -4 route | grep -E '10\.42\.|10\.88\.'
sudo wg show hc-vpn
sudo iptables -t nat -S POSTROUTING | head
sudo iptables -S DOCKER-USER
```

End to end (server A container to server B container):

```bash
# From a container on A
nc -zv 10.42.4.10 5432

# On B, confirm the real source and that it is not NATed
sudo tcpdump -ni hc-vpn 'host 10.42.2.15 and tcp port 5432'

# On B inside PostgreSQL
SELECT inet_client_addr();   -- expect 10.42.2.15
```

NGINX:

1. Deploy a web application on a non-access server without publishing a host port.
2. The rendered `upstream` in `nginx-sites/highcube-app-<id>.conf` points at

   `10.42.<n>.<m>:<port>`.
3. Stop `hc-vpn` on that server. The site is re-rendered without that replica (or with its

   host port), and returns to the container address once the handshake is fresh.

Regression:

- Single server installs without a pool behave exactly as before.
- Fixed IPs keep their addresses across `docker restart` and a host reboot.
- Large transfers across servers (for example `pg_dump` of 1 GB) complete without stalls
(MTU and MSS).

## 15. Out of scope

- Cross-server DNS names. A later phase can pass `--add-host hc-<id>:<ip>` at deploy for
applications that declare a dependency, so applications can keep using `hc-5` across
servers.
- IPv6 container addresses.
- Per-application network policies (who may talk to whom).
- Multiple hubs or direct member to member tunnels. All inter-server container traffic goes
through the hub today, the same as VPN traffic.

## 16. Code map

| Area | File and symbol |
| --- | --- |
| Block allocation, `AllowedIPs` | `src/admin/vpn/vpn_topology.cpp`: `allocateContainerBlock`, `Topology::renderConfig` |
| Topology inputs, push to agents | `src/admin/services/vpn_service.cpp`: `makeTopology`, `applyJson`, `pushAll`, `routingAddress`, `refreshRouting` |
| Settings and validation | `src/admin/services/settings_service.cpp`: network settings, pool validation |
| Per-server block, ordering | `src/admin/services/container_network_service.*` (new), `src/admin/agents/agent_hub.cpp`: register path, `deployReplica`, `applyFixedContainerIps`, `restartReplica` |
| Persistence | `migrations/026_server_container_subnet.sql`, `src/admin/db/repositories.cpp`, `src/admin/domain/models.hpp` |
| NGINX upstreams | `src/admin/proxy/nginx_proxy.cpp`: `renderApplicationSite`, new route probe; `src/admin/main.cpp` wiring |
| Protocol | `proto/highcube.proto`: `SET_CONTAINER_NETWORK`, `CONTAINER_NETWORK_RESULT` |
| Docker network | `src/agent/runtime/docker_runtime.cpp`: `ensureNetwork`, `reconcileNetwork`, `allocateHighcubeIp`, `pinContainer` |
| Message handling | `src/agent/connection/ws_client.cpp` |
| Host rules | `src/admin/vpn/device_script.cpp` (`hc-vpn-helper`: `containers`, `heal`), `src/agent/vpn/vpn_manager.cpp` |
| Panel | `src/admin/frontend/src/pages/ServerDetailPage.tsx`, `SettingsSector.tsx`, `DashboardState.tsx`, `i18n.ts` |
