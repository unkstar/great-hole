#!/usr/bin/env python3
"""RS FEC adaptive overhead matrix test — fixed-code rerun (2026-08-13).

8 algos x 6 loss patterns x 4 rates = 192 combinations.
Environment matches the original 2026-07-02 run: netns isolation,
100 Mbps / 100 ms RTT via tc netem on a veth pair, iperf3 TCP 10s.
Uses the FIXED build (raw-loss slot-eviction accounting +
peer_loss_rate split). Codec = rs (the deployed codec; the original
matrix ran lcrq with the buggy feedback loop).

Instance A = encoder in main ns; instance B = decoder in netns with
the loss pattern injected at the decoder (LossPattern drops in
DecodePacket, i.e. wire-equivalent loss for the A->B direction).
"""
import subprocess, time, json, csv, os, sys

BIN = "/home/ggcuser/great-hole/obj/src/great-hole"
CSV = "/tmp/fec-matrix-rs.csv"
DURATION = 10
VETH_A_IP = "10.99.2.1"
VETH_B_IP = "10.99.2.2"
TUN_A_IP = "10.99.1.1"
TUN_B_IP = "10.99.1.2"
NS = "fecrsns"

ANAME = {0: "Static", 1: "EWMA+Static", 2: "EWMA+Dynamic", 3: "PI",
         4: "MIMD", 5: "Quantile", 6: "BurstAware", 7: "Gradient"}
PNAME = {1: "Bernoulli", 2: "Gilbert", 3: "GilbertElliott",
         4: "Sinusoidal", 5: "Step", 6: "CongestionWave"}


def sh(cmd, ns=None):
    if ns:
        cmd = f"ip netns exec {ns} {cmd}"
    return subprocess.run(f"sudo {cmd}", shell=True, capture_output=True, text=True)


def lua(path, port_self, port_peer, peer_ip, tun, algo, pattern, rate):
    s = f"""m = hole.udp_dyn_mux({port_self})
c = m:create_channel('0123456789abcdef', '{peer_ip}', {port_peer})
t = hole.tun('{tun}')
local cfg = {{
    fec_codec = 'rs',
    timeout_ms = 4, overhead = 0.15, max_overhead = 0.50,
    repeat_ratio = 3.0, repeat_ratio_min = 1.0, repeat_ratio_max = 5.0,
    symbol_size = 1440, mtu = 1420, max_batch = 20, obfuscate = false,
    iv_len = 4, decode_window = 64, ping_interval_ms = 500,
    feedback_timeout_ms = 1000, feedback_stale_ms = 10000,
    ping_loss_threshold = 5, decode_timeout_ms = 200,
    algo = {algo}, safety_margin = 0.01,
    loss_window_groups = 50, loss_alpha = 0.1,
    test_drop_pattern = {pattern}, test_drop_rate = {rate},
    test_drop_rate2 = 0.005, test_drop_burst = 8,
}}
local sh_state = hole.fec_shared_state()
local enc = hole.fec_pipeline(t, {{}}, c, cfg, true, sh_state)
local dec = hole.fec_pipeline(c, {{}}, t, cfg, false, sh_state)
print('{tun} ready algo={algo} patt={pattern} rate={rate}')
hole.wait_for_exit()
dec:stop() enc:stop() t:stop() c:stop() m:stop()
"""
    with open(path, 'w') as f:
        f.write(s)


def setup_net():
    sh(f"ip netns del {NS} 2>/dev/null")
    sh(f"ip link del veth-rs0 2>/dev/null")
    sh(f"ip link del tun-rs-a 2>/dev/null")
    sh(f"pkill -9 -f 'matrix-rs-a.lua|matrix-rs-b.lua' 2>/dev/null")
    sh("pkill -9 iperf3 2>/dev/null")
    time.sleep(0.5)
    sh(f"ip netns add {NS}")
    sh("ip link add veth-rs0 type veth peer name veth-rs1")
    sh(f"ip addr add {VETH_A_IP}/24 dev veth-rs0")
    sh(f"ip link set veth-rs0 up")
    sh(f"ip link set veth-rs1 netns {NS}")
    sh(f"ip addr add {VETH_B_IP}/24 dev veth-rs1", ns=NS)
    sh(f"ip link set veth-rs1 up", ns=NS)
    sh(f"ip link set lo up", ns=NS)
    # netem on the veth: 100 Mbps, 50 ms one-way (100 ms RTT), matching 07-02 env
    sh("tc qdisc del dev veth-rs0 root 2>/dev/null")
    sh("tc qdisc add dev veth-rs0 root netem rate 100mbit delay 50ms")
    sh(f"tc qdisc del dev veth-rs1 root 2>/dev/null", ns=NS)
    sh(f"tc qdisc add dev veth-rs1 root netem rate 100mbit delay 50ms", ns=NS)
    # TUNs: A in main ns, B in netns
    sh("ip tuntap add dev tun-rs-a mode tun 2>/dev/null")
    sh(f"ip addr add {TUN_A_IP} peer {TUN_B_IP} dev tun-rs-a")
    sh("ip link set tun-rs-a up")
    sh("ip tuntap add dev tun-rs-b mode tun 2>/dev/null")
    sh(f"ip link set tun-rs-b netns {NS}")
    sh(f"ip addr add {TUN_B_IP} peer {TUN_A_IP} dev tun-rs-b", ns=NS)
    sh(f"ip link set tun-rs-b up", ns=NS)


def teardown_net():
    sh(f"pkill -9 -f 'matrix-rs-a.lua|matrix-rs-b.lua' 2>/dev/null")
    sh("pkill -9 iperf3 2>/dev/null")
    sh(f"ip netns del {NS} 2>/dev/null")
    sh("ip link del veth-rs0 2>/dev/null")
    sh("ip link del tun-rs-a 2>/dev/null")
    sh("tc qdisc del dev veth-rs0 root 2>/dev/null")


def run_one(algo, pattern, rate):
    pa, pb = 22000, 22001
    setup_net()
    lua("/tmp/matrix-rs-a.lua", pa, pb, VETH_B_IP, "tun-rs-a", algo, 0, 0.0)
    lua("/tmp/matrix-rs-b.lua", pb, pa, VETH_A_IP, "tun-rs-b", algo, pattern, rate)
    subprocess.run(f"sudo nohup {BIN} --startlua /tmp/matrix-rs-a.lua > /tmp/matrix-rs-a.log 2>&1 &",
                   shell=True, capture_output=True)
    subprocess.run(f"sudo ip netns exec {NS} nohup {BIN} --startlua /tmp/matrix-rs-b.lua > /tmp/matrix-rs-b.log 2>&1 &",
                   shell=True, capture_output=True)
    time.sleep(2)

    ping_ok = False
    for _ in range(8):
        time.sleep(1.5)
        pr = subprocess.run(["ping", "-c", "1", "-W", "2", TUN_B_IP],
                            capture_output=True, timeout=3)
        if pr.returncode == 0:
            ping_ok = True
            break
    if not ping_ok:
        return {"sent_mbps": -2, "recv_mbps": -2, "retrans": 0, "error": "negotiation"}

    subprocess.run(f"sudo ip netns exec {NS} nohup iperf3 -s -1 --json > /tmp/matrix-rs-srv.log 2>&1 &",
                   shell=True, capture_output=True)
    time.sleep(0.5)
    try:
        iperf = subprocess.run(
            ["iperf3", "-c", TUN_B_IP, "-t", str(DURATION), "-P", "2", "-J"],
            capture_output=True, text=True, timeout=DURATION + 10)
        d = json.loads(iperf.stdout)
        sent = d["end"]["sum_sent"]["bits_per_second"] / 1e6
        recv = d["end"]["sum_received"]["bits_per_second"] / 1e6
        retrans = d["end"]["sum_sent"].get("retransmits", 0)
        return {"sent_mbps": round(sent, 2), "recv_mbps": round(recv, 2),
                "retrans": retrans, "error": None}
    except Exception as e:
        return {"sent_mbps": -3, "recv_mbps": -3, "retrans": 0, "error": str(e)[:60]}
    finally:
        teardown_net()


def main():
    total = 8 * 6 * 4
    done = 0
    print(f"=== RS Matrix Test (fixed code): {total} combinations ===", flush=True)
    with open(CSV, 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(["algo", "algo_name", "pattern", "pattern_name", "rate",
                    "sent_mbps", "recv_mbps", "retrans", "error"])
    for algo in range(8):
        for pattern in range(1, 7):
            for rate in (0.01, 0.05, 0.10, 0.20):
                done += 1
                r = run_one(algo, pattern, rate)
                status = "OK" if r["error"] is None else f"ERR={r['error']}"
                print(f"[{done}/{total}] a={ANAME[algo]} p={PNAME[pattern]} "
                      f"r={rate:.2f} sent={r['sent_mbps']} recv={r['recv_mbps']} "
                      f"retr={r['retrans']} {status}", flush=True)
                with open(CSV, 'a', newline='') as f:
                    w = csv.writer(f)
                    w.writerow([algo, ANAME[algo], pattern, PNAME[pattern], rate,
                                r['sent_mbps'], r['recv_mbps'], r['retrans'],
                                r.get('error', '')])
    print("=== Complete ===", flush=True)


if __name__ == "__main__":
    main()
