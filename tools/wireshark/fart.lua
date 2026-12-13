-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Wireshark dissector for the FART MAC (Wireshark 4.2 Lua API).
--
-- fartd and fart-macsim export each MPDU in one UDP datagram to the
-- monitor port (default 17017): FART pseudo-header (64 bytes, version 1)
-- + the MPDU as on air. See include/fart/monitor.h for the pseudo-header
-- and src/mac/mac_frame.h for the frame format.
--
-- The dissector decodes the pseudo-header, the common MAC header, every
-- frame type, the TLVs of the management frames (HELLO, BEACON, JOIN,
-- ACCEPT, REJECT, LEAVE) and the callsign field. It reassembles
-- fragmented MSDUs and hands IPv4 / IPv6 payloads to the Wireshark IP
-- dissectors. Compressed payloads (FART-HC, types 0x44 and 0x46, see
-- include/fart/iphc.h) are rebuilt to full IPv4 / IPv6 datagrams first.
--
-- Signed control frames: FART signs, it never encrypts. Every byte of a
-- frame is readable here. The AUTH TLV (Ed25519 signature) is shown
-- field by field, but Wireshark does NOT verify the signature: it has no
-- key database. "signed" in the Info column means "an AUTH TLV is
-- present", not "the signature is good".
--
-- What the capturing station decided about the signature is in byte 14
-- of the monitor header (fart.ph.auth): verified, unknown key, key heard
-- and not verified, bad signature, denied key, replay, clock or not
-- signed. The dissector shows that state in the Info column of the
-- received management frames, with an expert warning or error for a bad
-- signature, a denied key and a replay. It is the verdict of the
-- station, not a check of Wireshark.
--
-- Key exchange: KEY_REQUEST (TLV 0x13) carries the key ids of stations
-- whose public key the sender wants, PUBKEY (TLV 0x14) the public key of
-- the sender. For a PUBKEY the dissector computes the fingerprint that
-- the operators compare over another channel (BLAKE2b-80 in Crockford base32, as
-- fart_key_fingerprint() in src/crypto/crypto.c).
--
-- Install: copy this file to ~/.local/lib/wireshark/plugins/
-- (see tools/wireshark/README.md).

local fart = Proto("fart", "FART MAC")

local DEFAULT_PORT = 17017
local PH_MIN_LEN = 64
local HDR_LEN = 10
local CS_LEN = 11

-- ------------------------------------------------------------ tables

local dir_names = { [0] = "RX", [1] = "TX" }

-- PHY profiles (src/phy/profiles.c). 0: the monitor does not know it.
local profile_names = {
    [0] = "not known",
    [1] = "gmsk-25k-r34", [2] = "qpsk-25k-r34", [3] = "qam16-25k-r12",
    [4] = "qam16-25k-r34", [5] = "qam64-25k-r34", [6] = "qam256-25k-r34",
    [7] = "qpsk-110k-r12", [8] = "qpsk-110k-r34", [9] = "qam16-110k-r12",
    [10] = "qam16-110k-r34", [11] = "qam64-110k-r34", [12] = "qam64-110k-r56",
    [13] = "qam256-110k-r34",
}

local type_names = {
    [0] = "DATA", [1] = "ACK", [2] = "RTS", [3] = "CTS", [4] = "HELLO",
    [5] = "BEACON", [6] = "JOIN", [7] = "ACCEPT", [8] = "LEAVE",
    [9] = "BLOCK_ACK", [10] = "BLOCK_ACK_REQ", [11] = "GRANT",
    [12] = "CHANNEL_SWITCH", [13] = "REJECT", [14] = "CODED",
}
-- Types that are defined in the frame format but not used yet.
local type_reserved = { [11] = true, [12] = true }
-- Management frames: common header + uid + TLVs.
local type_mgmt = { [4] = true, [5] = true, [6] = true, [7] = true,
                    [8] = true, [13] = true }
local type_vs = {}
for i = 0, 31 do
    local n = type_names[i]
    if n == nil then
        type_vs[i] = "reserved"
    elseif type_reserved[i] then
        type_vs[i] = n .. " (reserved)"
    elseif i == 5 then
        type_vs[i] = "BEACON (HELLO of a hotspot)"
    else
        type_vs[i] = n
    end
end

local pt_names = { [0x04] = "IPv4", [0x06] = "IPv6", [0x44] = "IPv4-HC",
                   [0x46] = "IPv6-HC", [0x52] = "Relay (via the hotspot)",
                   [0x7E] = "Test traffic" }

local tlv_names = {
    [0x01] = "CALLSIGN", [0x02] = "IPV4", [0x03] = "CAPS",
    [0x04] = "PHY_LIST", [0x05] = "IPV6",
    [0x06] = "HELLO_INT", [0x07] = "LOCATOR (reserved)",
    [0x08] = "AP_INFO", [0x09] = "AUTH", [0x0A] = "REQUEST",
    [0x0B] = "CHALLENGE", [0x0C] = "NONCE", [0x0D] = "LEASE",
    [0x0E] = "GATEWAY", [0x0F] = "DTN_NODE", [0x10] = "REASON",
    [0x11] = "ADDR", [0x12] = "ADDR_CONFLICT", [0x13] = "KEY_REQUEST",
    [0x14] = "PUBKEY", [0x15] = "DNS", [0x16] = "DNS6",
}
local tlv_reserved = { [0x07] = true }
-- Fixed value length of a TLV; the TLVs with a variable length are
-- checked in dissect_tlvs().
local tlv_fixed_len = {
    [0x02] = 5, [0x03] = 6, [0x06] = 2, [0x09] = 81,
    [0x0A] = 2, [0x0B] = 8, [0x0C] = 8, [0x0D] = 4, [0x0E] = 4,
    [0x11] = 1, [0x12] = 6, [0x14] = 32,
}
local KEYID_LEN = 8
local KEY_REQUEST_MAX = 4
local DNS4_MAX = 3   -- addresses of a DNS TLV that a receiver takes
local DNS6_MAX = 2

local AP_INFO_FIXED_LEN = 17
local NET_NAME_MAX = 32

local auth_alg_names = { [1] = "Ed25519 (RFC 8032, pure)" }
-- enum fart_mac_rx_auth: the result of the signature check of the
-- capturing station for a received frame (byte 14 of the monitor header)
local rx_auth_names = {
    [0] = "not checked", [1] = "verified", [2] = "unknown key",
    [3] = "key heard, not verified (a good signature of a heard key that no operator confirmed yet)",
    [4] = "bad signature", [5] = "denied key", [6] = "replay",
    [7] = "clock (signature time too far from the clock of the station)",
    [8] = "not signed",
}
-- the same, short, for the Info column
local rx_auth_info = {
    [1] = "verified", [2] = "unknown key", [3] = "key not verified",
    [4] = "BAD SIGNATURE", [5] = "denied", [6] = "replay", [7] = "clock",
    [8] = "not signed",
}
local dtn_scheme_names = { [1] = "ipn", [2] = "dtn" }
-- enum fart_mac_reject, names of fart_mac_reject_name()
local reason_names = {
    [0] = "none", [1] = "unknown-key", [2] = "bad-signature",
    [3] = "pool-exhausted", [4] = "policy", [5] = "stale-challenge",
    [6] = "not-signed", [7] = "bad-request", [8] = "clock",
    [9] = "address-in-use",
}
-- FART_REQ_* bits of REQUEST and of the offer in AP_INFO
local req_bits = { { 0x0001, "IPv4" }, { 0x0002, "IPv6" }, { 0x0004, "ipn" },
                   { 0x0008, "dtn" } }

local CS_ALPHABET = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/."

-- ------------------------------------------------------------ fields

local F = {
    -- pseudo-header
    ph         = ProtoField.none("fart.ph", "FART monitor header"),
    ph_magic   = ProtoField.string("fart.ph.magic", "Magic"),
    ph_version = ProtoField.uint8("fart.ph.version", "Header version"),
    ph_len     = ProtoField.uint8("fart.ph.len", "Header length"),
    dir        = ProtoField.uint8("fart.dir", "Direction", base.DEC, dir_names),
    phy_id     = ProtoField.uint8("fart.phy_id", "PHY profile", base.DEC, profile_names),
    ph_flags   = ProtoField.uint16("fart.ph.flags", "Monitor flags", base.HEX),
    crc_ok     = ProtoField.bool("fart.crc_ok", "PHY CRC OK", 16, nil, 0x0001),
    rssi_valid = ProtoField.bool("fart.ph.rssi_valid", "RSSI measured", 16, nil, 0x0002),
    snr_valid  = ProtoField.bool("fart.ph.snr_valid", "SNR measured", 16, nil, 0x0004),
    evm_valid  = ProtoField.bool("fart.ph.evm_valid", "EVM measured", 16, nil, 0x0008),
    cfo_valid  = ProtoField.bool("fart.ph.cfo_valid", "CFO measured", 16, nil, 0x0010),
    start_est  = ProtoField.bool("fart.ph.start_est", "Start is an estimate", 16, nil, 0x0020),
    sim        = ProtoField.bool("fart.sim", "Frame-level simulator (no samples, no measurements)", 16, nil, 0x0040),
    station    = ProtoField.uint16("fart.station", "Station", base.HEX),
    mpdu_len   = ProtoField.uint16("fart.ph.mpdu_len", "MPDU length"),
    ph_auth    = ProtoField.uint8("fart.ph.auth", "Signature check of the station", base.DEC, rx_auth_names),
    ph_res     = ProtoField.uint8("fart.ph.reserved", "Reserved", base.HEX),
    rec_seq    = ProtoField.uint32("fart.ph.record_seq", "Record number"),
    rate       = ProtoField.uint32("fart.sample_rate", "Sample rate (S/s)"),
    s_start    = ProtoField.uint64("fart.sample.start", "Burst start (sample index)"),
    s_end      = ProtoField.uint64("fart.sample.end", "Burst end (sample index)"),
    radio_time = ProtoField.double("fart.radio_time", "Radio time of burst start (s)"),
    air_us     = ProtoField.double("fart.airtime_us", "Burst length (us)"),
    time_abs   = ProtoField.absolute_time("fart.time", "Sender time", base.UTC),
    time_sim   = ProtoField.relative_time("fart.time_sim", "Simulated time"),
    rssi       = ProtoField.float("fart.rssi", "RSSI (dBFS)"),
    snr        = ProtoField.float("fart.snr", "SNR (dB)"),
    evm        = ProtoField.float("fart.evm", "EVM (dB)"),
    cfo        = ProtoField.float("fart.cfo", "CFO (Hz)"),

    -- common MAC header
    hdr        = ProtoField.none("fart.mac", "FART MAC frame"),
    ver_type   = ProtoField.uint8("fart.ver_type", "Version / type", base.HEX),
    version    = ProtoField.uint8("fart.version", "Protocol version", base.DEC, nil, 0xE0),
    ftype      = ProtoField.uint8("fart.type", "Frame type", base.DEC, type_vs, 0x1F),
    flags      = ProtoField.uint8("fart.flags", "Flags", base.HEX),
    f_retry    = ProtoField.bool("fart.flags.retry", "Retry", 8, nil, 0x01),
    f_more     = ProtoField.bool("fart.flags.more_frag", "More fragments", 8, nil, 0x02),
    f_noack    = ProtoField.bool("fart.flags.no_ack", "No ACK (reserved)", 8, nil, 0x04),
    f_mdata    = ProtoField.bool("fart.flags.rdg", "Sent in a reverse direction grant", 8, nil, 0x08),
    f_cs       = ProtoField.bool("fart.flags.callsign", "Callsign field present", 8, nil, 0x10),
    f_auth     = ProtoField.bool("fart.flags.auth", "Authentication trailer (reserved; signed frames use the AUTH TLV)", 8, nil, 0x20),
    f_agg      = ProtoField.bool("fart.flags.agg", "MPDU of an aggregate (no ACK, block acknowledgement)", 8, nil, 0x40),
    f_bareq    = ProtoField.bool("fart.flags.ba_req", "Last MPDU of the aggregate: BLOCK_ACK requested", 8, nil, 0x80),
    netid      = ProtoField.uint16("fart.network_id", "Network ID", base.HEX),
    dst        = ProtoField.uint16("fart.dst", "Destination", base.HEX),
    src        = ProtoField.uint16("fart.src", "Source", base.HEX),
    addr       = ProtoField.uint16("fart.addr", "Source or destination", base.HEX),
    conv       = ProtoField.string("fart.conv", "Conversation"),
    duration   = ProtoField.uint16("fart.duration", "Duration (100 us units)"),
    nav        = ProtoField.uint32("fart.nav", "NAV after this frame (us)"),

    -- DATA
    seqctl     = ProtoField.uint16("fart.seqctl", "Sequence control", base.HEX),
    seq        = ProtoField.uint16("fart.seq", "Sequence number", base.DEC, nil, 0xFFF0),
    frag       = ProtoField.uint16("fart.frag", "Fragment number", base.DEC, nil, 0x000F),
    ptype      = ProtoField.uint8("fart.payload_type", "Payload type", base.HEX, pt_names),
    payload    = ProtoField.bytes("fart.payload", "Payload"),
    -- ACK / CTS
    ack_sc     = ProtoField.uint16("fart.ack.seqctl", "Acknowledged sequence control", base.HEX),
    ack_seq    = ProtoField.uint16("fart.ack.seq", "Acknowledged sequence number", base.DEC, nil, 0xFFF0),
    ack_frag   = ProtoField.uint16("fart.ack.frag", "Acknowledged fragment number", base.DEC, nil, 0x000F),
    snr_raw    = ProtoField.int8("fart.snr_report_raw", "SNR report (0.5 dB steps, -128 = not known)"),
    ack_snr    = ProtoField.float("fart.ack.snr", "SNR of the acknowledged frame at the receiver (dB)"),
    ack_ber    = ProtoField.uint8("fart.ack.ber", "Bit error rate estimate (-10 log10 in 0.25 dB steps, 255 = not known)"),
    cts_snr    = ProtoField.float("fart.cts.snr", "SNR of the RTS at the receiver (dB)"),
    -- BLOCK_ACK / BLOCK_ACK_REQ
    ba_ssn_f   = ProtoField.uint16("fart.ba.ssn_field", "Window start field", base.HEX),
    ba_ssn     = ProtoField.uint16("fart.ba.ssn", "Window start: first MSDU the receiver waits for", base.DEC, nil, 0xFFF0),
    ba_snr     = ProtoField.float("fart.ba.snr", "SNR of the frame that asked for the BLOCK_ACK (dB)"),
    ba_ber     = ProtoField.uint8("fart.ba.ber", "Bit error rate estimate (-10 log10 in 0.25 dB steps, 255 = not known)"),
    ba_bitmap  = ProtoField.bytes("fart.ba.bitmap", "Bitmap of held MSDUs"),
    ba_held    = ProtoField.uint16("fart.ba.held", "Held MSDU (sequence number)"),
    ba_count   = ProtoField.uint8("fart.ba.held_count", "MSDUs held behind a gap"),
    ba_missing = ProtoField.uint16("fart.ba.missing", "Missing MSDU (sequence number)"),
    bar_ssn_f  = ProtoField.uint16("fart.bar.ssn_field", "Window start field", base.HEX),
    bar_ssn    = ProtoField.uint16("fart.bar.ssn", "Window start: oldest MSDU of the sender", base.DEC, nil, 0xFFF0),
    bar_res    = ProtoField.uint16("fart.bar.reserved", "Reserved bits", base.HEX, nil, 0x000F),
    -- management frames: HELLO, BEACON, JOIN, ACCEPT, LEAVE, REJECT
    uid        = ProtoField.uint32("fart.uid", "Station instance ID", base.HEX),
    tlv        = ProtoField.none("fart.tlv", "TLV"),
    tlv_type   = ProtoField.uint8("fart.tlv.type", "Type", base.HEX, tlv_names),
    tlv_len    = ProtoField.uint8("fart.tlv.len", "Length"),
    tlv_value  = ProtoField.bytes("fart.tlv.value", "Value"),
    callsign   = ProtoField.string("fart.callsign", "Callsign"),
    ipv4       = ProtoField.ipv4("fart.ipv4", "IPv4 address"),
    prefix     = ProtoField.uint8("fart.ipv4_prefix", "IPv4 prefix length"),
    caps       = ProtoField.uint32("fart.caps", "Capabilities", base.HEX),
    cap_frag   = ProtoField.bool("fart.caps.frag", "Reassembly of fragments", 32, nil, 0x00000001),
    cap_rts    = ProtoField.bool("fart.caps.rts_cts", "Answers RTS with CTS", 32, nil, 0x00000002),
    cap_ap     = ProtoField.bool("fart.caps.ap", "Hotspot (sends BEACON)", 32, nil, 0x00000004),
    cap_back   = ProtoField.bool("fart.caps.block_ack", "Receives aggregates, answers with BLOCK_ACK", 32, nil, 0x00000008),
    cap_rate   = ProtoField.bool("fart.caps.rate", "Selects the PHY profile of each DATA frame", 32, nil, 0x00000010),
    cap_harq   = ProtoField.bool("fart.caps.harq", "Chase combining of failed bursts in the receiver", 32, nil, 0x00000020),
    cap_ackber = ProtoField.bool("fart.caps.ack_ber", "ACK with the bit error rate byte", 32, nil, 0x00000040),
    cap_hc     = ProtoField.bool("fart.caps.hc", "FART-HC: receives and wants compressed IP headers", 32, nil, 0x00000080),
    cap_resp   = ProtoField.bool("fart.caps.resp_profile", "Sends ACK, BLOCK_ACK and CTS on the profile of the frame they answer", 32, nil, 0x00000100),
    cap_scan   = ProtoField.bool("fart.caps.scan", "Probe: the station looks for a hotspot", 32, nil, 0x00000200),
    cap_rdg    = ProtoField.bool("fart.caps.rdg", "Takes a reverse direction grant", 32, nil, 0x00000400),
    cap_hcula  = ProtoField.bool("fart.caps.hc_ula", "FART-HC: contexts of the callsign prefixes", 32, nil, 0x00000800),
    cap_addr   = ProtoField.bool("fart.caps.addr", "Address claims and conflict reports (ADDR, ADDR_CONFLICT)", 32, nil, 0x00001000),
    cap_harqir = ProtoField.bool("fart.caps.harq_ir", "Combines bursts of any redundancy version (incremental redundancy)", 32, nil, 0x00002000),
    cap_relay  = ProtoField.bool("fart.caps.relay", "Relay: the hotspot relays between its clients", 32, nil, 0x00004000),
    cap_cope   = ProtoField.bool("fart.caps.cope", "COPE: sends or decodes CODED frames", 32, nil, 0x00008000),
    cap_auth   = ProtoField.bool("fart.caps.auth_req", "Policy require: takes DATA only from stations whose key it knows", 32, nil, 0x00010000),
    cap_client = ProtoField.bool("fart.caps.client", "Role client", 32, nil, 0x00020000),
    cap_other  = ProtoField.uint32("fart.caps.other", "Other bits (reserved)", base.HEX, nil, 0xFFFC0000),
    -- node address claim (ADDR) and conflict report (ADDR_CONFLICT)
    addr_flags = ProtoField.uint8("fart.addr.flags", "Address claim", base.HEX),
    addr_fixed = ProtoField.bool("fart.addr.fixed", "Fixed: the station can not move", 8, nil, 0x01),
    addr_tent  = ProtoField.bool("fart.addr.tentative", "Tentative: taken a moment ago", 8, nil, 0x02),
    conf_addr  = ProtoField.uint16("fart.addr_conflict.addr", "Address used by two stations", base.HEX),
    conf_uid   = ProtoField.uint32("fart.addr_conflict.uid", "UID of the station that keeps it", base.HEX),
    max_mpdu   = ProtoField.uint16("fart.max_mpdu", "Largest receivable MPDU (bytes)"),
    hello_int  = ProtoField.uint16("fart.hello_int", "HELLO interval (100 ms units)"),
    phy_list   = ProtoField.uint8("fart.phy_list", "PHY profile that the station receives", base.DEC, profile_names),
    -- AP_INFO (BEACON)
    ap_flags   = ProtoField.uint8("fart.ap.flags", "Hotspot flags", base.HEX),
    ap_closed  = ProtoField.bool("fart.ap.closed", "Closed: a JOIN must have a good signature of a known key", 8, nil, 0x01),
    ap_uplink  = ProtoField.bool("fart.ap.uplink", "Uplink: the hotspot forwards the IP datagrams of its clients to another network", 8, nil, 0x02),
    ap_offer   = ProtoField.uint16("fart.ap.offer", "Offer", base.HEX),
    ap_o_ipv4  = ProtoField.bool("fart.ap.offer.ipv4", "IPv4 address", 16, nil, 0x0001),
    ap_o_ipv6  = ProtoField.bool("fart.ap.offer.ipv6", "IPv6 prefix", 16, nil, 0x0002),
    ap_o_ipn   = ProtoField.bool("fart.ap.offer.dtn_ipn", "DTN node number (ipn)", 16, nil, 0x0004),
    ap_o_eid   = ProtoField.bool("fart.ap.offer.dtn_eid", "DTN name (dtn)", 16, nil, 0x0008),
    ap_o_other = ProtoField.uint16("fart.ap.offer.other", "Other bits (reserved)", base.HEX, nil, 0xFFF0),
    ap_life    = ProtoField.uint16("fart.ap.challenge_lifetime", "Challenge lifetime (s)"),
    ap_epoch   = ProtoField.uint32("fart.ap.epoch", "Epoch (run of the hotspot)", base.HEX),
    ap_name    = ProtoField.string("fart.ap.name", "Network name"),
    -- AUTH. The signature is shown, never verified.
    auth_alg   = ProtoField.uint8("fart.auth.alg", "Algorithm", base.DEC, auth_alg_names),
    auth_keyid = ProtoField.bytes("fart.auth.key_id", "Key ID (first 8 bytes of the public key)"),
    auth_ctr   = ProtoField.uint64("fart.auth.counter", "Counter"),
    auth_time  = ProtoField.absolute_time("fart.auth.time", "Counter as time of the signer", base.UTC),
    auth_sig   = ProtoField.bytes("fart.auth.signature", "Signature"),
    auth_note  = ProtoField.string("fart.auth.note", "Note"),
    signed     = ProtoField.bool("fart.signed", "Frame has an AUTH TLV"),
    -- KEY_REQUEST and PUBKEY
    kr_keyid   = ProtoField.bytes("fart.key_request.key_id", "Key ID asked for"),
    kr_owner   = ProtoField.string("fart.key_request.owner", "Station that signed with this key earlier in the capture"),
    pub_key    = ProtoField.bytes("fart.pubkey.key", "Public key (Ed25519)"),
    pub_fp     = ProtoField.string("fart.pubkey.fingerprint", "Fingerprint (BLAKE2b-80, Crockford base32)"),
    pub_req_in = ProtoField.framenum("fart.pubkey.requested_in", "Last KEY_REQUEST for this key in frame", base.NONE, frametype.REQUEST),
    -- JOIN / ACCEPT / REJECT
    request    = ProtoField.uint16("fart.request", "Request", base.HEX),
    rq_ipv4    = ProtoField.bool("fart.request.ipv4", "IPv4 address", 16, nil, 0x0001),
    rq_ipv6    = ProtoField.bool("fart.request.ipv6", "IPv6 prefix", 16, nil, 0x0002),
    rq_ipn     = ProtoField.bool("fart.request.dtn_ipn", "DTN node number (ipn)", 16, nil, 0x0004),
    rq_eid     = ProtoField.bool("fart.request.dtn_eid", "DTN name (dtn)", 16, nil, 0x0008),
    rq_other   = ProtoField.uint16("fart.request.other", "Other bits (reserved)", base.HEX, nil, 0xFFF0),
    challenge  = ProtoField.bytes("fart.challenge", "Challenge"),
    nonce      = ProtoField.bytes("fart.nonce", "Nonce"),
    answer_to  = ProtoField.framenum("fart.answer_to", "Answer to the JOIN in frame", base.NONE, frametype.REQUEST),
    lease      = ProtoField.uint32("fart.lease", "Lease time (s)"),
    gateway    = ProtoField.ipv4("fart.gateway", "Gateway"),
    dns        = ProtoField.ipv4("fart.dns", "DNS server"),
    dns6       = ProtoField.ipv6("fart.dns6", "DNS server"),
    ipv6       = ProtoField.ipv6("fart.ipv6", "IPv6 prefix"),
    prefix6    = ProtoField.uint8("fart.ipv6_prefix", "IPv6 prefix length"),
    pool6      = ProtoField.uint8("fart.ipv6_pool_len", "Length of the IPv6 pool (sub-prefix 0 of it, as a /64, is the radio prefix)"),
    dtn_scheme = ProtoField.uint8("fart.dtn.scheme", "Scheme", base.DEC, dtn_scheme_names),
    dtn_ipn    = ProtoField.uint64("fart.dtn.ipn", "Node number"),
    dtn_node   = ProtoField.string("fart.dtn.node", "DTN node"),
    reason     = ProtoField.uint8("fart.reason", "Reason", base.DEC, reason_names),
    reason_txt = ProtoField.string("fart.reason.text", "Reason text"),
    -- callsign field (trailer)
    cs_field   = ProtoField.bytes("fart.callsign_field", "Callsign field (base 40)"),
    -- reassembly
    fr_single  = ProtoField.bool("fart.msdu.unfragmented", "Unfragmented MSDU"),
    fr_len     = ProtoField.uint32("fart.msdu.len", "Reassembled MSDU length"),
    fr_dup     = ProtoField.bool("fart.msdu.duplicate", "Duplicate fragment (already received)"),
    frg        = ProtoField.none("fart.fragment", "Fragment"),
    frg_seq    = ProtoField.uint16("fart.fragment.seq", "MSDU sequence number"),
    frg_index  = ProtoField.uint8("fart.fragment.index", "Fragment number (from 0)"),
    frg_more   = ProtoField.bool("fart.fragment.more", "More fragments follow"),
    frg_count  = ProtoField.uint8("fart.fragment.count", "Fragments in the MSDU"),
    frg_off    = ProtoField.uint32("fart.fragment.offset", "Offset in the MSDU"),
    fr_in      = ProtoField.framenum("fart.fragment.reassembled_in", "Reassembled in frame", base.NONE, frametype.NONE),
    fr_data    = ProtoField.bytes("fart.fragment.data", "Fragment data"),
    frs        = ProtoField.none("fart.fragments", "FART fragments"),
    frs_frag   = ProtoField.framenum("fart.fragments.fragment", "FART fragment", base.NONE, frametype.NONE),
    frs_count  = ProtoField.uint32("fart.fragments.count", "FART fragment count"),
    body       = ProtoField.bytes("fart.body", "Frame body"),
    -- FART-HC (payload types 0x44 and 0x46)
    hc         = ProtoField.none("fart.hc", "FART-HC"),
    hc_v4      = ProtoField.uint16("fart.hc.v4", "IPv4-HC base", base.HEX),
    hc_v4_tos  = ProtoField.uint16("fart.hc.tos", "TOS (1: inline)", base.DEC, nil, 0x8000),
    hc_v4_id   = ProtoField.uint16("fart.hc.id", "ID (0: left out, RFC 6864; 1: inline)", base.DEC, nil, 0x4000),
    hc_v4_df   = ProtoField.uint16("fart.hc.df", "DF", base.DEC, nil, 0x2000),
    hc_v4_ttl  = ProtoField.uint16("fart.hc.ttl", "TTL (0 inline, 1 = 1, 2 = 64, 3 = 255)", base.DEC, nil, 0x1800),
    hc_v4_nh   = ProtoField.uint16("fart.hc.nh", "NH (1: UDP compressed)", base.DEC, nil, 0x0400),
    hc_v4_src  = ProtoField.uint16("fart.hc.sam", "SRC (0 inline, 1 last octet, 3 from the HELLO)", base.DEC, nil, 0x0300),
    hc_v4_dst  = ProtoField.uint16("fart.hc.dam", "DST (0 inline, 1 last octet, 2 receiver, 3 broadcast)", base.DEC, nil, 0x00C0),
    hc_v4_spr  = ProtoField.uint16("fart.hc.spare", "Spare (0)", base.HEX, nil, 0x003F),
    hc_iphc    = ProtoField.uint16("fart.hc.iphc", "IPHC (RFC 6282)", base.HEX),
    hc_disp    = ProtoField.uint16("fart.hc.dispatch", "Dispatch (011)", base.DEC, nil, 0xE000),
    hc_tf      = ProtoField.uint16("fart.hc.tf", "TF", base.DEC, nil, 0x1800),
    hc_nh      = ProtoField.uint16("fart.hc.nh6", "NH (1: UDP compressed)", base.DEC, nil, 0x0400),
    hc_hlim    = ProtoField.uint16("fart.hc.hlim", "HLIM (0 inline, 1 = 1, 2 = 64, 3 = 255)", base.DEC, nil, 0x0300),
    hc_cid     = ProtoField.uint16("fart.hc.cid", "CID", base.DEC, nil, 0x0080),
    hc_sac     = ProtoField.uint16("fart.hc.sac", "SAC", base.DEC, nil, 0x0040),
    hc_sam     = ProtoField.uint16("fart.hc.sam6", "SAM", base.DEC, nil, 0x0030),
    hc_m       = ProtoField.uint16("fart.hc.m", "M (multicast)", base.DEC, nil, 0x0008),
    hc_dac     = ProtoField.uint16("fart.hc.dac", "DAC", base.DEC, nil, 0x0004),
    hc_dam     = ProtoField.uint16("fart.hc.dam6", "DAM", base.DEC, nil, 0x0003),
    hc_inline  = ProtoField.bytes("fart.hc.inline", "Inline header fields"),
    hc_udp     = ProtoField.uint8("fart.hc.udp_nhc", "UDP next header compression (RFC 6282 4.3.3)", base.HEX),
    hc_src     = ProtoField.string("fart.hc.src", "Source address"),
    hc_dst     = ProtoField.string("fart.hc.dst", "Destination address"),
    hc_note    = ProtoField.string("fart.hc.note", "Note"),
    hc_len     = ProtoField.uint32("fart.hc.rebuilt_len", "Rebuilt datagram length"),
    hc_saved   = ProtoField.uint32("fart.hc.saved", "Header bytes saved on air"),
}
local field_list = {}
for _, v in pairs(F) do field_list[#field_list + 1] = v end
fart.fields = field_list

local E = {
    malformed = ProtoExpert.new("fart.malformed", "Malformed frame",
                                expert.group.MALFORMED, expert.severity.ERROR),
    crc       = ProtoExpert.new("fart.crc_bad", "PHY CRC failed: the bytes are not reliable",
                                expert.group.CHECKSUM, expert.severity.WARN),
    version   = ProtoExpert.new("fart.bad_version", "Unknown protocol version",
                                expert.group.PROTOCOL, expert.severity.WARN),
    reserved  = ProtoExpert.new("fart.reserved", "Reserved frame type or field",
                                expert.group.PROTOCOL, expert.severity.NOTE),
    retry     = ProtoExpert.new("fart.retry", "Retransmission",
                                expert.group.SEQUENCE, expert.severity.NOTE),
    reasm     = ProtoExpert.new("fart.reassembly", "Reassembly problem",
                                expert.group.REASSEMBLE, expert.severity.WARN),
    partial   = ProtoExpert.new("fart.fragment.partial",
                                "First fragment only: the IP packet is cut at the end of this fragment; "
                                .. "length and checksum problems of IP and the layers above are expected",
                                expert.group.REASSEMBLE, expert.severity.NOTE),
    ph        = ProtoExpert.new("fart.ph.bad", "Bad monitor header",
                                expert.group.MALFORMED, expert.severity.ERROR),
    gap       = ProtoExpert.new("fart.ph.gap", "Monitor records lost before this one",
                                expert.group.SEQUENCE, expert.severity.WARN),
    hc_bad    = ProtoExpert.new("fart.hc.malformed", "FART-HC payload cannot be decoded",
                                expert.group.MALFORMED, expert.severity.ERROR),
    hc_noaddr = ProtoExpert.new("fart.hc.unknown", "FART-HC: an address cannot be rebuilt",
                                expert.group.UNDECODED, expert.severity.WARN),
    bad_sig   = ProtoExpert.new("fart.ph.auth.bad_signature",
                                "The station found a bad signature (its check, not one of Wireshark)",
                                expert.group.SECURITY, expert.severity.ERROR),
    denied    = ProtoExpert.new("fart.ph.auth.denied", "The station denies this key",
                                expert.group.SECURITY, expert.severity.WARN),
    replay    = ProtoExpert.new("fart.ph.auth.replay",
                                "The station saw this counter before: a replayed frame",
                                expert.group.SECURITY, expert.severity.ERROR),
    pub_id    = ProtoExpert.new("fart.pubkey.key_id_mismatch",
                                "The first 8 bytes of the PUBKEY are not the key ID of the AUTH TLV",
                                expert.group.PROTOCOL, expert.severity.WARN),
}
fart.experts = { E.malformed, E.crc, E.version, E.reserved, E.retry, E.reasm,
                 E.partial, E.ph, E.gap, E.hc_bad, E.hc_noaddr, E.bad_sig,
                 E.denied, E.replay, E.pub_id }

fart.prefs.udp_port = Pref.uint("UDP port", DEFAULT_PORT,
                                "UDP port of the FART monitor export")
fart.prefs.reassemble = Pref.bool("Reassemble fragmented MSDUs", true,
                                  "Join the fragments of an MSDU and decode it in the last fragment")
fart.prefs.dissect_frags = Pref.bool("Dissect fragments", false,
    "Also give the first fragment of an IPv4 / IPv6 MSDU to the IP dissector. "
    .. "The packet is cut at the end of the fragment, so IP and the layers above "
    .. "show length and checksum problems. Off: a fragment shows as data with "
    .. "'Reassembled in frame N', as with ip.defragment.")
fart.prefs.hc_prefix = Pref.string("IPv6 radio prefix (FART-HC context 0)", "fd00:73::/64",
    "The /64 prefix of the radio link (net.ipv6 of fartd, or the sub-prefix 0 of the "
    .. "IPv6 pool of the hotspot). FART-HC rebuilds context addresses with it.")

local ip_dis = Dissector.get("ip")
local ipv6_dis = Dissector.get("ipv6")
local data_dis = Dissector.get("data")

-- ------------------------------------------------------ fingerprint

-- Fingerprint of a public key, as fart_key_fingerprint() in
-- src/crypto/crypto.c makes it: BLAKE2b (RFC 7693) with a 10-byte
-- digest of the 32 key bytes, no key, written as 16 characters of
-- Crockford base32 in four groups. Wireshark 4.2 runs Lua 5.2, which has
-- no 64-bit integers. So a 64-bit word here is a pair of 32-bit halves
-- (hi, lo) in two arrays, and the bit operations come from the library
-- "bit" that Wireshark has with Lua 5.2 and 5.4. Its results are signed,
-- "% TWO32" brings them to 0 .. 2^32 - 1.
local bor, bxor = bit.bor, bit.bxor
local lshift, rshift = bit.lshift, bit.rshift
local TWO32 = 4294967296

local B2_IV = { -- hi, lo of the 8 words
    0x6a09e667, 0xf3bcc908, 0xbb67ae85, 0x84caa73b,
    0x3c6ef372, 0xfe94f82b, 0xa54ff53a, 0x5f1d36f1,
    0x510e527f, 0xade682d1, 0x9b05688c, 0x2b3e6c1f,
    0x1f83d9ab, 0xfb41bd6b, 0x5be0cd19, 0x137e2179,
}
local B2_SIGMA = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
    { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
    { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
    { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
    { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
}
local CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"

-- v[a] = v[a] + v[b] + m[x]
local function b2_add3(vh, vl, a, b, mh, ml, x)
    local l = vl[a] + vl[b] + ml[x]
    local c = math.floor(l / TWO32)
    vl[a] = l - c * TWO32
    vh[a] = (vh[a] + vh[b] + mh[x] + c) % TWO32
end

-- v[a] = v[a] + v[b]
local function b2_add2(vh, vl, a, b)
    local l = vl[a] + vl[b]
    local c = l >= TWO32 and 1 or 0
    vl[a] = l - c * TWO32
    vh[a] = (vh[a] + vh[b] + c) % TWO32
end

-- v[d] = (v[d] xor v[a]) rotated right by n bits (16, 24, 32 or 63)
local function b2_xor_rot(vh, vl, d, a, n)
    local h = bxor(vh[d], vh[a]) % TWO32
    local l = bxor(vl[d], vl[a]) % TWO32
    if n == 32 then
        vh[d], vl[d] = l, h
    elseif n == 63 then -- left by 1
        vh[d] = bor(lshift(h, 1), rshift(l, 31)) % TWO32
        vl[d] = bor(lshift(l, 1), rshift(h, 31)) % TWO32
    else
        vh[d] = bor(rshift(h, n), lshift(l, 32 - n)) % TWO32
        vl[d] = bor(rshift(l, n), lshift(h, 32 - n)) % TWO32
    end
end

local function b2_g(vh, vl, mh, ml, a, b, c, d, x, y)
    b2_add3(vh, vl, a, b, mh, ml, x)
    b2_xor_rot(vh, vl, d, a, 32)
    b2_add2(vh, vl, c, d)
    b2_xor_rot(vh, vl, b, c, 24)
    b2_add3(vh, vl, a, b, mh, ml, y)
    b2_xor_rot(vh, vl, d, a, 16)
    b2_add2(vh, vl, c, d)
    b2_xor_rot(vh, vl, b, c, 63)
end

-- BLAKE2b with a 10-byte digest of up to 128 bytes (a Lua array of byte
-- values): one block, no key. Returns the 10 digest bytes.
local function blake2b_80(bytes)
    local mh, ml = {}, {}
    for w = 0, 15 do
        local lo, hi = 0, 0
        for k = 3, 0, -1 do
            lo = lo * 256 + (bytes[8 * w + k + 1] or 0)
            hi = hi * 256 + (bytes[8 * w + k + 5] or 0)
        end
        mh[w], ml[w] = hi, lo
    end
    local hh, hl, vh, vl = {}, {}, {}, {}
    for i = 0, 7 do
        hh[i], hl[i] = B2_IV[2 * i + 1], B2_IV[2 * i + 2]
        vh[i + 8], vl[i + 8] = hh[i], hl[i]
    end
    hl[0] = bxor(hl[0], 0x0101000A) % TWO32 -- 10-byte digest, no key
    for i = 0, 7 do vh[i], vl[i] = hh[i], hl[i] end
    vl[12] = bxor(vl[12], #bytes) % TWO32   -- byte count of the message
    vh[14], vl[14] = TWO32 - 1 - vh[14], TWO32 - 1 - vl[14] -- last block
    for r = 0, 11 do
        local s = B2_SIGMA[r % 10 + 1]
        b2_g(vh, vl, mh, ml, 0, 4, 8, 12, s[1], s[2])
        b2_g(vh, vl, mh, ml, 1, 5, 9, 13, s[3], s[4])
        b2_g(vh, vl, mh, ml, 2, 6, 10, 14, s[5], s[6])
        b2_g(vh, vl, mh, ml, 3, 7, 11, 15, s[7], s[8])
        b2_g(vh, vl, mh, ml, 0, 5, 10, 15, s[9], s[10])
        b2_g(vh, vl, mh, ml, 1, 6, 11, 12, s[11], s[12])
        b2_g(vh, vl, mh, ml, 2, 7, 8, 13, s[13], s[14])
        b2_g(vh, vl, mh, ml, 3, 4, 9, 14, s[15], s[16])
    end
    local out = {}
    for i = 0, 1 do -- the first 10 bytes are in the words 0 and 1
        for _, w in ipairs({ bxor(bxor(hl[i], vl[i]), vl[i + 8]) % TWO32,
                             bxor(bxor(hh[i], vh[i]), vh[i + 8]) % TWO32 }) do
            for _ = 1, 4 do
                if #out < 10 then out[#out + 1] = w % 256 end
                w = math.floor(w / 256)
            end
        end
    end
    return out
end

-- Fingerprint text ("VBGN-427J-6XZK-4V7T") of a public key, given as a
-- Lua array of its 32 byte values: 80 bits, 5 bits per character, most
-- significant bit first.
local function key_fingerprint(pub)
    local d = blake2b_80(pub)
    local acc, nb, s = 0, 0, {}
    for i = 1, 10 do
        acc = acc * 256 + d[i]
        nb = nb + 8
        while nb >= 5 do
            nb = nb - 5
            local q = math.floor(acc / 2 ^ nb)
            acc = acc - q * 2 ^ nb
            s[#s + 1] = CROCKFORD:sub(q + 1, q + 1)
        end
    end
    local t = table.concat(s)
    return t:sub(1, 4) .. "-" .. t:sub(5, 8) .. "-" .. t:sub(9, 12) .. "-" .. t:sub(13, 16)
end

-- ------------------------------------------------------------ helpers

local function bit(v, mask) -- mask is a power of 2
    return math.floor(v / mask) % 2 == 1
end

local function hex16(v) return string.format("0x%04X", v) end

local function addr_str(v)
    if v == 0xFFFF then return "broadcast" end
    return hex16(v)
end

local function nav_str(us)
    if us >= 1000 then return string.format("%.1f ms", us / 1000) end
    return string.format("%d us", us)
end

-- Base-40 callsign field: 11 bytes little-endian, first character is the
-- least significant digit, value 0 (space) ends the callsign.
local function callsign_unpack(r)
    local v = {}
    for i = 0, CS_LEN - 1 do v[i] = r:range(i, 1):uint() end
    local out = {}
    for _ = 1, 16 do
        local rem = 0
        for b = CS_LEN - 1, 0, -1 do
            local cur = rem * 256 + v[b]
            v[b] = math.floor(cur / 40)
            rem = cur % 40
        end
        if rem == 0 then break end
        out[#out + 1] = CS_ALPHABET:sub(rem + 1, rem + 1)
    end
    local rest = 0
    for i = 0, CS_LEN - 1 do rest = rest + v[i] end
    return table.concat(out), rest == 0
end

local function snr_byte(tree, r, field)
    local raw = r:int()
    tree:add(F.snr_raw, r)
    if raw == -128 then
        -- no float item: a NaN field would match numeric filters
        tree:add(r, "SNR: not known (-128)")
        return "snr not known"
    end
    tree:add(field, r, raw * 0.5)
    return string.format("snr %.1f dB", raw * 0.5)
end

-- ------------------------------------------------------- reassembly
-- Wireshark 4.2 Lua has no reassembly API. The first pass keeps the
-- fragments per (station, src, seq); the result is stored per frame
-- number, so later passes and a click on a frame give the same tree.

local reasm = {}    -- key -> { n = next fragment, parts = {}, frames = {} }
local finfo = {}    -- frame number -> what the first pass found
local last_rec = {} -- monitor source -> last record number
local join_seen = {} -- client:nonce -> frame number of the JOIN
local hc_map = {}    -- node address -> IPv4 address (number) of its HELLO / BEACON
local key_owner = {} -- key id (hex) -> station that signed with it
local key_asked = {} -- key id (hex) -> frame number of the last KEY_REQUEST
local fp_cache = {}  -- public key (hex) -> fingerprint

function fart.init()
    reasm = {}
    finfo = {}
    last_rec = {}
    join_seen = {}
    hc_map = {}
    key_owner = {}
    key_asked = {}
end

local function reassemble(pinfo, key, frag, more, retry, body)
    if pinfo.visited then return finfo[pinfo.number] end
    local info = {}
    local st = reasm[key]
    if frag == 0 then
        if st and st.n > 0 and retry and st.parts[0] then
            info.dup = true
            finfo[pinfo.number] = info
            return info
        end
        st = { n = 0, parts = {}, frames = {}, off = 0 }
        reasm[key] = st
    end
    if st == nil then
        info.problem = "first fragment not seen"
    elseif st.parts[frag] then
        info.dup = true
    elseif frag ~= st.n then
        info.problem = string.format("fragment %d missing", st.n)
        reasm[key] = nil
    else
        st.parts[frag] = body
        st.frames[#st.frames + 1] = { num = pinfo.number, off = st.off, len = body:len() }
        info.offset = st.off
        st.off = st.off + body:len()
        st.n = frag + 1
        if not more then
            local ba = ByteArray.new()
            for i = 0, frag do ba:append(st.parts[i]) end
            info.msdu = ba
            info.parts = st.frames
            info.count = frag + 1
            info.reasm_in = pinfo.number
            for _, p in ipairs(st.frames) do
                if p.num ~= pinfo.number then
                    finfo[p.num] = finfo[p.num] or {}
                    finfo[p.num].reasm_in = pinfo.number
                    finfo[p.num].count = frag + 1
                end
            end
            reasm[key] = nil
        end
    end
    finfo[pinfo.number] = info
    return info
end

-- ------------------------------------------- FART-HC (0x44 and 0x46)
--
-- Same rules as src/net/iphc.c. The receiver of a frame is its MAC
-- destination: a left-out address of "the receiver" is the address of
-- that node. IPv4 addresses come from the HELLO / BEACON frames of the
-- capture (hc_map), IPv6 addresses from the node addresses
-- (fe80::ff:fe00:NNNN) and the prefix preference (context 0).

local function bits(v, shift, width) return math.floor(v / 2 ^ shift) % 2 ^ width end

local function hc_fail(msg) error({ hc = msg }, 0) end

-- "fd00:73::/64" -> 16 numbers, or nil
local function parse_ipv6(s)
    s = s and s:match("^%s*([%x:]+)")
    if not s then return nil end
    local function groups(str)
        local g = {}
        if str == "" then return g end
        for x in (str .. ":"):gmatch("([^:]*):") do
            if not x:match("^%x%x?%x?%x?$") then return nil end
            g[#g + 1] = tonumber(x, 16)
        end
        return g
    end
    local head, tail = s:match("^(.-)::(.*)$")
    local hg, tg
    if head then
        hg, tg = groups(head), groups(tail)
        if not hg or not tg or #hg + #tg > 7 then return nil end
    else
        hg, tg = groups(s), {}
        if not hg or #hg ~= 8 then return nil end
    end
    local all = {}
    for _, x in ipairs(hg) do all[#all + 1] = x end
    for _ = 1, 8 - #hg - #tg do all[#all + 1] = 0 end
    for _, x in ipairs(tg) do all[#all + 1] = x end
    local b = {}
    for _, x in ipairs(all) do
        b[#b + 1] = math.floor(x / 256)
        b[#b + 1] = x % 256
    end
    return b
end

local function fmt4(b) return string.format("%d.%d.%d.%d", b[1], b[2], b[3], b[4]) end
local function ip4_bytes(n)
    return { bits(n, 24, 8), bits(n, 16, 8), bits(n, 8, 8), n % 256 }
end

local function fmt6(b)
    local g = {}
    for i = 1, 16, 2 do g[#g + 1] = b[i] * 256 + b[i + 1] end
    -- the longest run of zero groups becomes "::"
    local bs, bl, i = 0, 0, 1
    while i <= 8 do
        if g[i] == 0 then
            local j = i
            while j <= 8 and g[j] == 0 do j = j + 1 end
            if j - i > bl then bs, bl = i, j - i end
            i = j
        else
            i = i + 1
        end
    end
    local function part(a, z)
        local t = {}
        for k = a, z do t[#t + 1] = string.format("%x", g[k]) end
        return table.concat(t, ":")
    end
    if bl < 2 then return part(1, 8) end
    return part(1, bs - 1) .. "::" .. part(bs + bl, 8)
end

-- Bounded reader over a ByteArray: a read past the end is an error.
local function hc_reader(ba)
    local r = { ba = ba, pos = 0, len = ba:len() }
    function r.u8()
        if r.pos >= r.len then hc_fail("payload too short") end
        local v = r.ba:get_index(r.pos)
        r.pos = r.pos + 1
        return v
    end
    function r.bytes(n)
        local t = {}
        for k = 1, n do t[k] = r.u8() end
        return t
    end
    return r
end

-- UDP header as NHC (11110 C P1 P0): ports and checksum.
local function hc_udp(r)
    local d = r.u8()
    if bits(d, 3, 5) ~= 0x1E then
        hc_fail(string.format("next header compression 0x%02X is not UDP", d))
    end
    if bits(d, 2, 1) == 1 then hc_fail("UDP checksum left out (FART never does that)") end
    local p, sp, dp = d % 4
    if p == 0 then
        local b = r.bytes(4)
        sp, dp = b[1] * 256 + b[2], b[3] * 256 + b[4]
    elseif p == 1 then
        local b = r.bytes(3)
        sp, dp = b[1] * 256 + b[2], 0xF000 + b[3]
    elseif p == 2 then
        local b = r.bytes(3)
        sp, dp = 0xF000 + b[1], b[2] * 256 + b[3]
    else
        local b = r.u8()
        sp, dp = 0xF0B0 + bits(b, 4, 4), 0xF0B0 + b % 16
    end
    return { d = d, sp = sp, dp = dp, ck = r.bytes(2) }
end

-- IPv4 of a node from the HELLO frames: on the first pass from the map,
-- later from what the first pass saw for this frame.
local function hc_lookup(pinfo, node)
    local key = "hc" .. pinfo.number .. ":" .. node
    if not pinfo.visited then finfo[key] = hc_map[node] or false end
    return finfo[key] or nil
end

-- the upper 24 bits for a "last octet" address: from the receiver, the
-- sender or any station of the capture
local function hc_upper24(pinfo, h)
    local ip = hc_lookup(pinfo, h.dst) or hc_lookup(pinfo, h.src)
    if not ip then
        local key = "hcany" .. pinfo.number
        if not pinfo.visited then
            finfo[key] = false
            for _, v in pairs(hc_map) do finfo[key] = v break end
        end
        ip = finfo[key] or nil
    end
    return ip
end

local function hc_v4(r, pinfo, h, st)
    local b0, b1 = r.u8(), r.u8()
    if b1 % 64 ~= 0 then hc_fail("spare bits are not 0") end
    if b0 % 4 == 2 then hc_fail("SRC 10 is reserved") end
    local id_inline, df = bits(b0, 6, 1) == 1, bits(b0, 5, 1) == 1
    if not id_inline and not df then hc_fail("ID left out without DF") end
    local tos = bits(b0, 7, 1) == 1 and r.u8() or 0
    local id = { 0, 0 }
    if id_inline then id = r.bytes(2) else st.notes[#st.notes + 1] = "ID left out (RFC 6864): shown as 0" end
    local ttlc = bits(b0, 3, 2)
    local ttl = ttlc == 0 and r.u8() or ({ 1, 64, 255 })[ttlc]
    local udp = bits(b0, 2, 1) == 1
    local proto = udp and 17 or r.u8()
    local function addr(mode, node, what)
        if mode == 0 then return r.bytes(4), "inline" end
        if mode == 1 then
            local last = r.u8()
            local up = hc_upper24(pinfo, h)
            if not up then
                st.unknown = what .. ": last octet, no IPv4 address of this subnet known yet"
                return { 0, 0, 0, last }, "last octet, subnet not known"
            end
            local b = ip4_bytes(up)
            b[4] = last
            return b, "last octet inline"
        end
        if mode == 3 and what == "destination" then
            return { 255, 255, 255, 255 }, "limited broadcast"
        end
        local ip = node ~= 0xFFFF and hc_lookup(pinfo, node)
        if not ip then
            st.unknown = string.format("%s: address of %s not known yet (no HELLO in the capture)",
                                       what, addr_str(node))
            return { 0, 0, 0, 0 }, "not known yet"
        end
        return ip4_bytes(ip), "from the HELLO of " .. addr_str(node)
    end
    local src, sn = addr(b0 % 4, h.src, "source")
    local dst, dn = addr(bits(b1, 6, 2), h.dst, "destination")
    st.hdr_end = r.pos
    local u = udp and hc_udp(r) or nil
    local rest = r.len - r.pos
    local total = 20 + (u and 8 or 0) + rest
    if total > 0xFFFF then hc_fail("datagram longer than 65535 bytes") end
    local o = { 0x45, tos, math.floor(total / 256), total % 256, id[1], id[2],
                df and 0x40 or 0, 0, ttl, proto, 0, 0 }
    for _, x in ipairs(src) do o[#o + 1] = x end
    for _, x in ipairs(dst) do o[#o + 1] = x end
    local sum = 0
    for k = 1, 20, 2 do sum = sum + o[k] * 256 + o[k + 1] end
    while sum > 0xFFFF do sum = (sum % 0x10000) + math.floor(sum / 0x10000) end
    sum = 0xFFFF - sum
    o[11], o[12] = math.floor(sum / 256), sum % 256
    st.src = fmt4(src) .. " (" .. sn .. ")"
    st.dst = fmt4(dst) .. " (" .. dn .. ")"
    return o, u, total
end

local LL = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0 }

local function hc_v6(r, pinfo, h, st)
    local b0, b1 = r.u8(), r.u8()
    if bits(b0, 5, 3) ~= 3 then hc_fail("not the IPHC dispatch 011") end
    if bits(b1, 7, 1) == 1 then hc_fail("CID set: FART uses only context 0") end
    local tf, sac, sam = bits(b0, 3, 2), bits(b1, 6, 1) == 1, bits(b1, 4, 2)
    local m, dac, dam = bits(b1, 3, 1) == 1, bits(b1, 2, 1) == 1, b1 % 4
    if m and dac then hc_fail("unicast-prefix-based multicast is not used") end
    if not m and dac and dam == 0 then hc_fail("DAC 1 with DAM 00 is reserved") end
    local tc, fl = 0, 0
    if tf == 0 then
        local t = r.bytes(4)
        tc = (t[1] % 64) * 4 + math.floor(t[1] / 64)
        fl = (t[2] % 16) * 65536 + t[3] * 256 + t[4]
    elseif tf == 1 then
        local t = r.bytes(3)
        tc = math.floor(t[1] / 64)
        fl = (t[1] % 16) * 65536 + t[2] * 256 + t[3]
    elseif tf == 2 then
        local t = r.u8()
        tc = (t % 64) * 4 + math.floor(t / 64)
    end
    local udp = bits(b0, 2, 1) == 1
    local nh = udp and 17 or r.u8()
    local hl = b0 % 4 == 0 and r.u8() or ({ 1, 64, 255 })[b0 % 4]
    local pfx = parse_ipv6(fart.prefs.hc_prefix)
    local function addr(mode, ctx, node, what)
        if ctx and mode == 0 then return { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, "unspecified" end
        if mode == 0 then return r.bytes(16), "inline" end
        local a, how = {}, "link-local"
        local p = LL
        if ctx then
            how = "radio prefix (context 0)"
            p = pfx or { 0, 0, 0, 0, 0, 0, 0, 0 }
            if not pfx then st.unknown = what .. ": the IPv6 radio prefix preference is not valid" end
        end
        for k = 1, 8 do a[k] = p[k] end
        if mode == 1 then
            for _, x in ipairs(r.bytes(8)) do a[#a + 1] = x end
            return a, how .. ", 64-bit IID inline"
        end
        for _, x in ipairs({ 0, 0, 0, 0xff, 0xfe, 0 }) do a[#a + 1] = x end
        if mode == 2 then
            for _, x in ipairs(r.bytes(2)) do a[#a + 1] = x end
            return a, how .. ", 16-bit node address inline"
        end
        if node == 0 or node == 0xFFFF then
            st.unknown = what .. ": derived from the broadcast address"
        end
        a[15], a[16] = math.floor(node / 256), node % 256
        return a, how .. ", from node " .. addr_str(node)
    end
    local src, sn = addr(sam, sac, h.src, "source")
    local dst, dn
    if m then
        dst = { 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }
        if dam == 0 then
            dst = r.bytes(16)
        elseif dam == 1 then
            dst[2] = r.u8()
            local b = r.bytes(5)
            for k = 1, 5 do dst[11 + k] = b[k] end
        elseif dam == 2 then
            dst[2] = r.u8()
            local b = r.bytes(3)
            for k = 1, 3 do dst[13 + k] = b[k] end
        else
            dst[2] = 2
            dst[16] = r.u8()
        end
        dn = "multicast, " .. ({ [0] = "128", "48", "32", "8" })[dam] .. " bits inline"
    else
        dst, dn = addr(dam, dac, h.dst, "destination")
    end
    st.hdr_end = r.pos
    local u = udp and hc_udp(r) or nil
    local rest = r.len - r.pos
    local plen = (u and 8 or 0) + rest
    if plen > 0xFFFF then hc_fail("payload longer than 65535 bytes") end
    local o = { 0x60 + math.floor(tc / 16), (tc % 16) * 16 + math.floor(fl / 65536),
                bits(fl, 8, 8), fl % 256, math.floor(plen / 256), plen % 256, nh, hl }
    for _, x in ipairs(src) do o[#o + 1] = x end
    for _, x in ipairs(dst) do o[#o + 1] = x end
    st.src = fmt6(src) .. " (" .. sn .. ")"
    st.dst = fmt6(dst) .. " (" .. dn .. ")"
    return o, u, 40 + plen
end

-- Decode a compressed MSDU, show the fields, hand the rebuilt datagram
-- to the IP dissector.
local function dissect_hc(tvb, pinfo, root, ptype, h)
    local tree = root:add(F.hc, tvb())
    local v6 = ptype == 0x46
    tree:set_text(v6 and "FART-HC IPv6 (RFC 6282 IPHC)" or "FART-HC IPv4")
    if tvb:len() >= 2 then
        local base = tree:add(v6 and F.hc_iphc or F.hc_v4, tvb(0, 2))
        local list = v6 and { F.hc_disp, F.hc_tf, F.hc_nh, F.hc_hlim, F.hc_cid, F.hc_sac,
                              F.hc_sam, F.hc_m, F.hc_dac, F.hc_dam }
                         or { F.hc_v4_tos, F.hc_v4_id, F.hc_v4_df, F.hc_v4_ttl, F.hc_v4_nh,
                              F.hc_v4_src, F.hc_v4_dst, F.hc_v4_spr }
        for _, f in ipairs(list) do base:add(f, tvb(0, 2)) end
    end
    local st = { notes = {} }
    local r = hc_reader(tvb:bytes())
    local ok, o, u, total = pcall(v6 and hc_v6 or hc_v4, r, pinfo, h, st)
    if not ok then
        local msg = type(o) == "table" and o.hc or ("decoder error: " .. tostring(o))
        tree:add_proto_expert_info(E.hc_bad, msg)
        data_dis:call(tvb, pinfo, root)
        return
    end
    if st.hdr_end > 2 then tree:add(F.hc_inline, tvb(2, st.hdr_end - 2)) end
    if u then
        tree:add(F.hc_udp, tvb(st.hdr_end, 1)):append_text(
            string.format(" (ports %d -> %d)", u.sp, u.dp))
    end
    tree:add(F.hc_src, tvb(0, 2), st.src):set_generated()
    tree:add(F.hc_dst, tvb(0, 2), st.dst):set_generated()
    for _, n in ipairs(st.notes) do tree:add(F.hc_note, tvb(0, 2), n):set_generated() end
    tree:add(F.hc_len, tvb(0, 2), total):set_generated()
    tree:add(F.hc_saved, tvb(0, 2), total - tvb:len()):set_generated()
    if st.unknown then
        tree:add_proto_expert_info(E.hc_noaddr, st.unknown)
        data_dis:call(tvb(r.pos):tvb(), pinfo, root)
        return
    end
    -- the rebuilt datagram: header, UDP header, the rest as it was
    local hex = {}
    for _, x in ipairs(o) do hex[#hex + 1] = string.format("%02x", x) end
    if u then
        local ulen = total - (v6 and 40 or 20)
        for _, x in ipairs({ math.floor(u.sp / 256), u.sp % 256, math.floor(u.dp / 256), u.dp % 256,
                             math.floor(ulen / 256), ulen % 256, u.ck[1], u.ck[2] }) do
            hex[#hex + 1] = string.format("%02x", x)
        end
    end
    local ba = ByteArray.new(table.concat(hex))
    if r.pos < r.len then ba:append(tvb:bytes(r.pos)) end
    local t = ba:tvb("FART-HC rebuilt")
    if v6 then ipv6_dis:call(t, pinfo, root) else ip_dis:call(t, pinfo, root) end
end

-- --------------------------------------------------- frame bodies

local function payload_handoff(tvb, pinfo, tree, ptype, h)
    if ptype == 0x04 then
        ip_dis:call(tvb, pinfo, tree)
    elseif ptype == 0x06 then
        ipv6_dis:call(tvb, pinfo, tree)
    elseif (ptype == 0x44 or ptype == 0x46) and h then
        dissect_hc(tvb, pinfo, tree, ptype, h)
    else
        data_dis:call(tvb, pinfo, tree)
    end
end

local function dissect_data(mpdu, body_end, pinfo, tree, root, h, ctx)
    if body_end < 13 then
        tree:add_proto_expert_info(E.malformed, "DATA shorter than 13 bytes")
        return "DATA (malformed)"
    end
    local sc_r = mpdu(10, 2)
    local sc = sc_r:le_uint()
    local seq, frag = math.floor(sc / 16), sc % 16
    local more = bit(h.flags, 0x02)
    local single = frag == 0 and not more
    local ptype = mpdu(12, 1):uint()
    local plen = body_end - 13
    local prange = plen > 0 and mpdu(13, plen) or nil
    local info = string.format("DATA %s → %s seq %d", addr_str(h.src), addr_str(h.dst), seq)
    if bit(h.flags, 0x40) then
        info = info .. (bit(h.flags, 0x80) and " [aggregate, last: BLOCK_ACK requested]"
                                            or " [aggregate]")
        if not single then
            tree:add_proto_expert_info(E.malformed, "fragment in an aggregate")
        end
    elseif bit(h.flags, 0x80) then
        tree:add_proto_expert_info(E.malformed, "BA_REQ flag without the AGG flag")
    end

    -- Reassembly first: the Fragment subtree shows its result.
    local fi = {}
    if not single and ctx.crc_ok and fart.prefs.reassemble and plen > 0 then
        local key = string.format("%d:%d:%d", ctx.station, h.src, seq)
        fi = reassemble(pinfo, key, frag, more, bit(h.flags, 0x01),
                        mpdu:bytes(13, plen)) or {}
    end

    local st = tree:add_le(F.seqctl, sc_r)
    st:add_le(F.seq, sc_r)
    st:add_le(F.frag, sc_r)
    if single then
        st:append_text(string.format(" (seq %d, unfragmented)", seq))
    else
        local pos = fi.count and string.format("%d of %d", frag + 1, fi.count)
                              or string.format("%d", frag + 1)
        local ft = tree:add(F.frg, sc_r)
        ft:set_text(string.format("Fragment %s of MSDU seq %d%s", pos, seq,
                                  more and ", more follow" or ", last"))
        ft:add(F.frg_seq, sc_r, seq):set_generated()
        ft:add(F.frg_index, sc_r, frag):set_generated()
        ft:add(F.frg_more, mpdu(1, 1), more):set_generated()
        if fi.count then ft:add(F.frg_count, sc_r, fi.count):set_generated() end
        if fi.offset then ft:add(F.frg_off, sc_r, fi.offset):set_generated() end
        if fi.reasm_in then ft:add(F.fr_in, sc_r, fi.reasm_in):set_generated() end
        st:append_text(string.format(" (seq %d, fragment %s)", seq, pos))
        info = info .. " fragment " .. (fi.count and string.format("%d/%d", frag + 1, fi.count)
                                                  or tostring(frag + 1))
        if more and not fi.count then info = info .. " [more]" end
    end
    tree:add(F.ptype, mpdu(12, 1))

    if single then
        tree:add(F.fr_single, sc_r, true):set_generated()
        if prange then
            tree:add(F.payload, prange)
            local t = prange:tvb()
            ctx.handoff = function() payload_handoff(t, pinfo, root, ptype, h) end
        end
    elseif fi.msdu then
        -- this frame completes the MSDU: list the fragments, decode the MSDU
        if prange then tree:add(F.fr_data, prange) end
        local list = {}
        for _, p in ipairs(fi.parts) do
            list[#list + 1] = string.format("#%d(%d)", p.num, p.len)
        end
        local total = fi.msdu:len()
        local msdu_tvb = fi.msdu:tvb("Reassembled MSDU")
        local fs = tree:add(F.frs, msdu_tvb())
        fs:set_text(string.format("%d FART fragments (%d bytes): %s", #fi.parts, total,
                                  table.concat(list, ", ")))
        fs:set_generated()
        for _, p in ipairs(fi.parts) do
            fs:add(F.frs_frag, msdu_tvb(p.off, p.len), p.num):set_text(
                string.format("Frame: %d, payload: %d-%d (%d bytes)", p.num, p.off,
                              p.off + p.len - 1, p.len))
        end
        fs:add(F.frs_count, msdu_tvb(), #fi.parts):set_generated()
        fs:add(F.fr_len, msdu_tvb(), total):set_generated()
        info = info .. string.format(" [MSDU %d B reassembled]", total)
        ctx.handoff = function() payload_handoff(msdu_tvb, pinfo, root, ptype, h) end
    elseif prange then
        -- a fragment that is not the last one: data, with a link
        local it = tree:add(F.fr_data, prange)
        local what = frag == 0 and "first fragment" or "continuation"
        it:set_text(string.format("Data: %s of MSDU seq %d (%d bytes)%s", what, seq, plen,
                    fi.reasm_in and string.format(", reassembled in frame %d", fi.reasm_in) or ""))
        if fi.reasm_in then it:add(F.fr_in, sc_r, fi.reasm_in):set_generated() end
        if fi.dup then
            tree:add(F.fr_dup, sc_r, true):set_generated()
            info = info .. " [duplicate]"
        end
        if fi.problem then tree:add_proto_expert_info(E.reasm, fi.problem) end
        if not ctx.crc_ok then
            tree:add_proto_expert_info(E.reasm, "Fragment with a bad CRC: not used for reassembly")
        end
        if fi.reasm_in then info = info .. string.format(" reassembled in #%d", fi.reasm_in) end
        if frag == 0 and fart.prefs.dissect_frags and ctx.crc_ok and not fi.dup
           and (ptype == 0x04 or ptype == 0x06) then
            info = info .. " [IP truncated]"
            it:add_proto_expert_info(E.partial)
            local t = prange:tvb()
            ctx.handoff = function()
                local ok = pcall(payload_handoff, t, pinfo, root, ptype)
                if not ok then root:add_proto_expert_info(E.partial) end
            end
        end
    end
    if not ctx.crc_ok and ctx.handoff and prange then
        -- bytes of a bad frame are not reliable: show them, do not decode
        local t = prange:tvb()
        ctx.handoff = function() data_dis:call(t, pinfo, root) end
    end
    return info
end

local function dissect_ack(mpdu, body_end, tree, h)
    if body_end < 13 then
        tree:add_proto_expert_info(E.malformed, "ACK shorter than 13 bytes")
        return "ACK (malformed)"
    end
    local sc_r = mpdu(10, 2)
    local sc = sc_r:le_uint()
    local st = tree:add_le(F.ack_sc, sc_r)
    st:add_le(F.ack_seq, sc_r)
    st:add_le(F.ack_frag, sc_r)
    local s = snr_byte(tree, mpdu(12, 1), F.ack_snr)
    local info = string.format("ACK %s → %s seq %d", addr_str(h.src),
                               addr_str(h.dst), math.floor(sc / 16))
    if sc % 16 ~= 0 then info = info .. string.format(" frag %d", sc % 16) end
    if body_end >= 14 then
        -- optional: only between stations with the capability ACK_BER
        local ber = mpdu(13, 1):uint()
        tree:add(F.ack_ber, mpdu(13, 1)):append_text(ber == 255 and " (not known)"
            or string.format(" (BER %.1e)", 10 ^ (-ber / 40)))
        if ber ~= 255 then s = s .. string.format(" ber %.1e", 10 ^ (-ber / 40)) end
    end
    if body_end > 14 then
        tree:add_proto_expert_info(E.malformed, "extra bytes after the ACK")
    end
    return info .. " " .. s
end

-- BLOCK_ACK: window start and the bitmap of the MSDUs behind a gap.
local function dissect_ba(mpdu, body_end, tree, h)
    if body_end < 22 then
        tree:add_proto_expert_info(E.malformed, "BLOCK_ACK shorter than 22 bytes")
        return "BLOCK_ACK (malformed)"
    end
    local sr = mpdu(10, 2)
    local v = sr:le_uint()
    local ssn = math.floor(v / 16)
    local st = tree:add_le(F.ba_ssn_f, sr)
    st:add_le(F.ba_ssn, sr)
    if v % 16 ~= 0 then
        st:add_proto_expert_info(E.reserved, "reserved bits of the window start field are set")
    end
    local s = snr_byte(tree, mpdu(12, 1), F.ba_snr)
    local ber = mpdu(13, 1):uint()
    tree:add(F.ba_ber, mpdu(13, 1)):append_text(ber == 255 and " (not known)"
        or string.format(" (BER %.1e)", 10 ^ (-ber / 40)))
    local br = mpdu(14, 8)
    local bt = tree:add(F.ba_bitmap, br)
    local held, last = {}, -1
    for k = 0, 63 do
        if bit(br(math.floor(k / 8), 1):uint(), 2 ^ (k % 8)) then
            held[#held + 1] = (ssn + k) % 4096
            last = k
        end
    end
    for _, q in ipairs(held) do
        bt:add(F.ba_held, br, q):set_generated()
    end
    -- the MSDUs before the last held one that are not there
    local missing = {}
    for k = 0, last - 1 do
        if not bit(br(math.floor(k / 8), 1):uint(), 2 ^ (k % 8)) then
            missing[#missing + 1] = (ssn + k) % 4096
            bt:add(F.ba_missing, br, (ssn + k) % 4096):set_generated()
        end
    end
    bt:add(F.ba_count, br, #held):set_generated()
    if bit(br(0, 1):uint(), 0x01) then
        bt:add_proto_expert_info(E.malformed, "bit 0 of the bitmap is set: the window start is never held")
    end
    local info = string.format("BLOCK_ACK %s → %s next %d", addr_str(h.src), addr_str(h.dst), ssn)
    if #held > 0 then
        info = info .. string.format(", %d held, %d missing", #held, #missing)
        bt:append_text(string.format(" (%d held, %d missing before them)", #held, #missing))
    else
        info = info .. ", all received"
        bt:append_text(" (nothing held: all MSDUs before the window start are done)")
    end
    if body_end > 22 then
        tree:add_proto_expert_info(E.malformed, "extra bytes after the BLOCK_ACK")
    end
    return info .. " " .. s
end

local function dissect_bar(mpdu, body_end, tree, h, nav_us)
    if body_end < 12 then
        tree:add_proto_expert_info(E.malformed, "BLOCK_ACK_REQ shorter than 12 bytes")
        return "BLOCK_ACK_REQ (malformed)"
    end
    local sr = mpdu(10, 2)
    local v = sr:le_uint()
    local st = tree:add_le(F.bar_ssn_f, sr)
    st:add_le(F.bar_ssn, sr)
    st:add_le(F.bar_res, sr)
    if v % 16 ~= 0 then
        st:add_proto_expert_info(E.reserved, "reserved bits of the window start field are set")
    end
    local info = string.format("BLOCK_ACK_REQ %s → %s from %d NAV %s", addr_str(h.src),
                               addr_str(h.dst), math.floor(v / 16), nav_str(nav_us))
    if body_end > 12 then
        tree:add_proto_expert_info(E.malformed, "extra bytes after the BLOCK_ACK_REQ")
    end
    return info
end

-- Names of the FART_REQ_* bits in v, for example "IPv4+ipn".
local function req_str(v)
    local n = {}
    for _, b in ipairs(req_bits) do
        if bit(v, b[1]) then n[#n + 1] = b[2] end
    end
    if v >= 0x10 then n[#n + 1] = string.format("0x%04X", v - v % 16) end
    return #n > 0 and table.concat(n, "+") or "nothing"
end

local function hex_str(r) return r:bytes():tohex(true) end

-- AP_INFO of a BEACON: what the hotspot offers and the challenge that a
-- client copies into its JOIN.
local function tlv_ap_info(ti, v, l, out)
    local fl = ti:add(F.ap_flags, v(0, 1))
    fl:add(F.ap_closed, v(0, 1))
    fl:add(F.ap_uplink, v(0, 1))
    local offer = v(1, 2):le_uint()
    local ot = ti:add_le(F.ap_offer, v(1, 2))
    ot:append_text(" (" .. req_str(offer) .. ")")
    for _, f in ipairs({ F.ap_o_ipv4, F.ap_o_ipv6, F.ap_o_ipn, F.ap_o_eid, F.ap_o_other }) do
        ot:add_le(f, v(1, 2))
    end
    ti:add_le(F.ap_life, v(3, 2))
    ti:add_le(F.ap_epoch, v(5, 4))
    ti:add(F.challenge, v(9, 8))
    out.closed = bit(v(0, 1):uint(), 0x01)
    out.uplink = bit(v(0, 1):uint(), 0x02)
    out.name = ""
    if l > AP_INFO_FIXED_LEN then
        out.name = v(AP_INFO_FIXED_LEN, l - AP_INFO_FIXED_LEN):string()
        ti:add(F.ap_name, v(AP_INFO_FIXED_LEN, l - AP_INFO_FIXED_LEN))
    end
    return string.format("\"%s\", %s%s, offers %s, challenge %s for %d s", out.name,
                         out.closed and "closed" or "open",
                         out.uplink and ", uplink" or "", req_str(offer),
                         hex_str(v(9, 8)), v(3, 2):le_uint())
end

-- AUTH: Ed25519 signature over the whole MPDU without the 64 signature
-- bytes, behind the tag "FART-AUTH-1\0" (see mac_frame.h). Wireshark
-- shows the fields. It does not verify the signature.
local function tlv_auth(ti, v, out)
    ti:add(F.auth_alg, v(0, 1))
    ti:add(F.auth_keyid, v(1, 8))
    ti:add_le(F.auth_ctr, v(9, 8))
    -- The counter is the Unix time of the signer in ms. A test without a
    -- wall clock counts from 1: show a time only for a plausible value
    -- (2001 .. 2096).
    local c = v(9, 8):le_uint64()
    if c >= UInt64(1000000000000) and c < UInt64(4000000000000) then
        ti:add(F.auth_time, v(9, 8), NSTime.new((c / 1000):tonumber(),
                                                 (c % 1000):tonumber() * 1000000)):set_generated()
    end
    ti:add(F.auth_sig, v(17, 64))
    ti:add(F.auth_note, v(17, 64), "signature not verified by Wireshark"):set_generated()
    out.auth = true
    out.auth_key_id = hex_str(v(1, 8))
    local alg = v(0, 1):uint()
    if auth_alg_names[alg] == nil then
        ti:add_proto_expert_info(E.reserved, "unknown signature algorithm " .. alg)
    end
    return string.format("key %s, counter %s, signature not verified by Wireshark",
                         hex_str(v(1, 8)), tostring(c))
end

local function tlv_dtn_node(ti, v, l, out)
    local scheme = v(0, 1):uint()
    ti:add(F.dtn_scheme, v(0, 1))
    local node
    if scheme == 1 and l == 9 then
        ti:add_le(F.dtn_ipn, v(1, 8))
        node = "ipn:" .. tostring(v(1, 8):le_uint64()) .. ".0"
        ti:add(F.dtn_node, v(1, 8), node):set_generated()
    elseif scheme == 2 and l >= 2 then
        node = v(1, l - 1):string()
        ti:add(F.dtn_node, v(1, l - 1))
    elseif scheme == 1 or scheme == 2 then
        ti:add_proto_expert_info(E.malformed, "wrong TLV length")
        return "bad length"
    else
        if l > 1 then ti:add(F.tlv_value, v(1, l - 1)) end
        return "unknown scheme " .. scheme
    end
    out.dtn = out.dtn or node
    return node
end

local function dissect_tlvs(mpdu, off, body_end, tree, pinfo, out)
    while off < body_end do
        if off + 2 > body_end then
            tree:add_proto_expert_info(E.malformed, "TLV header cut off")
            return
        end
        local t = mpdu(off, 1):uint()
        local l = mpdu(off + 1, 1):uint()
        local name = tlv_names[t] or "unknown"
        if off + 2 + l > body_end then
            local ti = tree:add(F.tlv, mpdu(off, body_end - off))
            ti:set_text(string.format("TLV %s: length %d beyond the frame", name, l))
            ti:add_proto_expert_info(E.malformed, "TLV runs past the end of the frame")
            return
        end
        local ti = tree:add(F.tlv, mpdu(off, 2 + l))
        ti:add(F.tlv_type, mpdu(off, 1))
        ti:add(F.tlv_len, mpdu(off + 1, 1))
        local v = l > 0 and mpdu(off + 2, l) or nil
        local text
        local fixed = tlv_fixed_len[t]
        if (fixed and l ~= fixed)
           or (t == 0x01 and (l < 1 or l > 16))
           or (t == 0x08 and (l < AP_INFO_FIXED_LEN or l > AP_INFO_FIXED_LEN + NET_NAME_MAX))
           or (t == 0x05 and l ~= 17 and l ~= 18)
           or ((t == 0x0F or t == 0x10) and l < 1)
           or (t == 0x13 and (l < KEYID_LEN or l > KEY_REQUEST_MAX * KEYID_LEN
                              or l % KEYID_LEN ~= 0))
           or (t == 0x15 and l < 4) or (t == 0x16 and l < 16) then
            if v then ti:add(F.tlv_value, v) end
            ti:add_proto_expert_info(E.malformed, string.format("wrong %s TLV length", name))
            text = "bad length"
        elseif t == 0x01 then
            local cs = v:string()
            ti:add(F.callsign, v)
            out.callsign = cs
            text = cs
        elseif t == 0x02 then
            ti:add(F.ipv4, mpdu(off + 2, 4))
            ti:add(F.prefix, mpdu(off + 6, 1))
            out.ipv4_n = mpdu(off + 2, 4):uint()
            out.ipv4 = string.format("%s/%d", tostring(mpdu(off + 2, 4):ipv4()),
                                     mpdu(off + 6, 1):uint())
            text = out.ipv4
        elseif t == 0x03 then
            local c = ti:add_le(F.caps, mpdu(off + 2, 4))
            for _, f in ipairs({ F.cap_frag, F.cap_rts, F.cap_ap, F.cap_back,
                                 F.cap_rate, F.cap_harq, F.cap_ackber,
                                 F.cap_hc, F.cap_resp, F.cap_scan, F.cap_rdg, F.cap_hcula,
                                 F.cap_addr, F.cap_harqir, F.cap_relay, F.cap_cope,
                                 F.cap_auth, F.cap_client, F.cap_other }) do
                c:add_le(f, mpdu(off + 2, 4))
            end
            ti:add_le(F.max_mpdu, mpdu(off + 6, 2))
            text = string.format("caps 0x%08X, max MPDU %d", mpdu(off + 2, 4):le_uint(),
                                 mpdu(off + 6, 2):le_uint())
        elseif t == 0x05 then
            ti:add(F.ipv6, v(0, 16))
            ti:add(F.prefix6, v(16, 1))
            out.ipv6 = string.format("%s/%d", tostring(v(0, 16):ipv6()), v(16, 1):uint())
            text = out.ipv6
            if l == 18 then
                ti:add(F.pool6, v(17, 1))
                text = text .. string.format(", pool /%d", v(17, 1):uint())
            end
        elseif t == 0x04 then
            local ids = {}
            for i = 0, l - 1 do
                ti:add(F.phy_list, mpdu(off + 2 + i, 1))
                ids[#ids + 1] = tostring(mpdu(off + 2 + i, 1):uint())
            end
            text = "profiles " .. table.concat(ids, ", ")
        elseif t == 0x06 then
            local hi = mpdu(off + 2, 2):le_uint()
            ti:add_le(F.hello_int, mpdu(off + 2, 2)):append_text(
                string.format(" (%.1f s)", hi / 10))
            text = string.format("%.1f s", hi / 10)
        elseif t == 0x08 then
            text = tlv_ap_info(ti, v, l, out)
        elseif t == 0x09 then
            text = tlv_auth(ti, v, out)
            if off + 2 + l ~= body_end then
                -- a station drops such a frame: bytes after the AUTH TLV
                -- would not be clearly inside the signature
                ti:add_proto_expert_info(E.malformed, "AUTH is not the last TLV")
                text = text .. " [not the last TLV]"
            end
        elseif t == 0x0A then
            local rq = v:le_uint()
            local rt = ti:add_le(F.request, v)
            for _, f in ipairs({ F.rq_ipv4, F.rq_ipv6, F.rq_ipn, F.rq_eid, F.rq_other }) do
                rt:add_le(f, v)
            end
            out.request = req_str(rq)
            rt:append_text(" (" .. out.request .. ")")
            text = out.request
        elseif t == 0x0B then
            ti:add(F.challenge, v)
            text = hex_str(v)
        elseif t == 0x0C then
            ti:add(F.nonce, v)
            out.nonce = hex_str(v)
            out.nonce_r = v
            text = out.nonce
        elseif t == 0x0D then
            ti:add_le(F.lease, v)
            out.lease = v:le_uint()
            text = out.lease .. " s"
        elseif t == 0x0E then
            ti:add(F.gateway, v)
            out.gateway = tostring(v:ipv4())
            text = out.gateway
        elseif t == 0x0F then
            text = tlv_dtn_node(ti, v, l, out)
        elseif t == 0x15 or t == 0x16 then
            -- whole addresses up to the count; a receiver ignores the rest
            local w = t == 0x15 and 4 or 16
            local n = math.min(math.floor(l / w), t == 0x15 and DNS4_MAX or DNS6_MAX)
            local a = {}
            for i = 0, n - 1 do
                local r = v(i * w, w)
                ti:add(t == 0x15 and F.dns or F.dns6, r)
                a[#a + 1] = t == 0x15 and tostring(r:ipv4()) or tostring(r:ipv6())
            end
            if l > n * w then ti:add(F.tlv_value, v(n * w, l - n * w)) end
            text = table.concat(a, ", ")
            out.dns = (out.dns and out.dns .. ", " or "") .. text
        elseif t == 0x11 then
            local fl = v:uint()
            local at = ti:add(F.addr_flags, v)
            at:add(F.addr_fixed, v)
            at:add(F.addr_tent, v)
            text = (fl % 2 == 1) and "fixed" or
                   ((math.floor(fl / 2) % 2 == 1) and "automatic, tentative" or "automatic")
            out.addr_claim = text
        elseif t == 0x12 then
            ti:add_le(F.conf_addr, v(0, 2))
            ti:add_le(F.conf_uid, v(2, 4))
            text = string.format("0x%04X is used twice, UID %08X keeps it",
                                 v(0, 2):le_uint(), v(2, 4):le_uint())
            out.addr_conflict = text
        elseif t == 0x13 then
            out.kreq = out.kreq or {}
            local ids = {}
            for i = 0, l - KEYID_LEN, KEYID_LEN do
                local r = v(i, KEYID_LEN)
                out.kreq[#out.kreq + 1] = { item = ti:add(F.kr_keyid, r), r = r, id = hex_str(r) }
                ids[#ids + 1] = hex_str(r)
            end
            text = table.concat(ids, ", ")
        elseif t == 0x14 then
            local pk = hex_str(v)
            local fp = fp_cache[pk]
            if fp == nil then
                local b = {}
                for i = 0, 31 do b[i + 1] = v(i, 1):uint() end
                fp = key_fingerprint(b)
                fp_cache[pk] = fp
            end
            local kt = ti:add(F.pub_key, v)
            ti:add(F.pub_fp, v, fp):set_generated()
            out.pub = { item = kt, r = v, id = hex_str(v(0, KEYID_LEN)), fp = fp }
            text = "fingerprint " .. fp
        elseif t == 0x10 then
            local code = v(0, 1):uint()
            ti:add(F.reason, v(0, 1))
            out.reason = reason_names[code] or string.format("reason %d", code)
            text = out.reason
            if l > 1 then
                ti:add(F.reason_txt, v(1, l - 1))
                out.reason_text = v(1, l - 1):string()
                text = text .. ": " .. out.reason_text
            end
        else
            if v then ti:add(F.tlv_value, v) end
            if tlv_reserved[t] then
                ti:add_proto_expert_info(E.reserved, "reserved TLV type")
                text = "reserved"
            else
                text = "unknown type, skipped"
            end
        end
        ti:set_text(string.format("TLV %s (0x%02X), %d bytes: %s", name, t, l, text))
        off = off + 2 + l
    end
end

-- KEY_REQUEST and PUBKEY of a management frame: whose key is asked for
-- (the station that signed with the key id earlier in the capture), the
-- request a PUBKEY answers, and a PUBKEY that does not fit the AUTH TLV.
-- Returns the text for the Info column.
local function dissect_keys(pinfo, h, ctx, out, who)
    local text = ""
    if out.auth_key_id and ctx.crc_ok and not pinfo.visited then
        key_owner[out.auth_key_id] = who
    end
    if out.kreq then
        local names = {}
        for i, k in ipairs(out.kreq) do
            local slot = "kr" .. pinfo.number .. ":" .. i
            if not pinfo.visited then
                finfo[slot] = key_owner[k.id]
                if ctx.crc_ok then key_asked[k.id] = pinfo.number end
            end
            local owner = finfo[slot]
            if owner then k.item:add(F.kr_owner, k.r, owner):set_generated() end
            names[#names + 1] = owner or k.id
        end
        text = text .. ", asks for the key of " .. table.concat(names, ", ")
    end
    if out.pub then
        local p = out.pub
        if not pinfo.visited then finfo["pk" .. pinfo.number] = key_asked[p.id] end
        local rq = finfo["pk" .. pinfo.number]
        if rq then p.item:add(F.pub_req_in, p.r, rq):set_generated() end
        if not out.auth_key_id then
            p.item:add_proto_expert_info(E.pub_id, "PUBKEY in a frame without an AUTH TLV")
        elseif out.auth_key_id ~= p.id then
            p.item:add_proto_expert_info(E.pub_id, string.format(
                "PUBKEY starts with %s, the AUTH TLV has the key ID %s", p.id, out.auth_key_id))
        end
        text = text .. ", shows its key " .. p.fp
    end
    return text
end

-- HELLO, BEACON, JOIN, ACCEPT, LEAVE, REJECT: uid + TLVs.
local function dissect_mgmt(mpdu, body_end, pinfo, tree, h, ftype, ctx)
    local tname = type_names[ftype]
    if body_end < 14 then
        tree:add_proto_expert_info(E.malformed, tname .. " shorter than 14 bytes")
        return tname .. " (malformed)"
    end
    tree:add_le(F.uid, mpdu(10, 4))
    local out = {}
    dissect_tlvs(mpdu, 14, body_end, tree, pinfo, out)
    tree:add(F.signed, mpdu(10, 4), out.auth == true):set_generated()
    local who = addr_str(h.src) .. (out.callsign and (" " .. out.callsign) or "")
    local keyinfo = dissect_keys(pinfo, h, ctx, out, who)
    -- FART-HC: the IPv4 address that a station announces is the one that
    -- a compressed IPv4 header leaves out
    if (ftype == 4 or ftype == 5) and out.ipv4_n and ctx.crc_ok and not pinfo.visited then
        hc_map[h.src] = out.ipv4_n
    end

    -- ACCEPT and REJECT carry the nonce of the JOIN they answer.
    if out.nonce and ctx.crc_ok and (ftype == 6 or ftype == 7 or ftype == 13) then
        if not pinfo.visited then
            if ftype == 6 then
                join_seen[string.format("%d:%s", h.src, out.nonce)] = pinfo.number
            else
                finfo["join" .. pinfo.number] =
                    join_seen[string.format("%d:%s", h.dst, out.nonce)]
            end
        end
        local jn = finfo["join" .. pinfo.number]
        if jn then tree:add(F.answer_to, out.nonce_r, jn):set_generated() end
    end

    local info
    if ftype == 5 then
        info = "BEACON " .. who
        if out.name then
            info = info .. string.format(" \"%s\" %s", out.name, out.closed and "closed" or "open")
        end
        if out.ipv4 then info = info .. " " .. out.ipv4 end
    elseif ftype == 6 then
        info = string.format("JOIN %s → hotspot %s, wants %s", who, addr_str(h.dst),
                             out.request or "IPv4")
    elseif ftype == 7 then
        info = string.format("ACCEPT %s → %s", who, addr_str(h.dst))
        for _, k in ipairs({ "ipv4", "ipv6", "dtn" }) do
            if out[k] then info = info .. " " .. out[k] end
        end
        if out.lease then info = info .. string.format(" lease %d s", out.lease) end
    elseif ftype == 13 then
        info = string.format("REJECT %s → %s %s", who, addr_str(h.dst), out.reason or "(no reason)")
        if out.reason_text then info = info .. " (" .. out.reason_text .. ")" end
    else
        info = tname .. " " .. who
        if out.ipv4 then info = info .. " " .. out.ipv4 end
    end
    -- "signed" = an AUTH TLV is present. The signature is not verified
    -- here: the word after it is what the capturing station decided.
    if out.auth then info = info .. ", signed" end
    if ctx.dir == 0 and rx_auth_info[ctx.auth] then
        info = info .. ", " .. rx_auth_info[ctx.auth]
    end
    return info .. keyinfo
end

-- ------------------------------------------------------------ MAC

local function dissect_mac(mpdu, pinfo, root, ctx)
    local len = mpdu:len()
    local tree = root:add(fart, mpdu(), "FART MAC frame")
    if len < HDR_LEN then
        tree:add_proto_expert_info(E.malformed, "shorter than the 10-byte common header")
        return "malformed (" .. len .. " bytes)"
    end
    local b0 = mpdu(0, 1):uint()
    local ver, ftype = math.floor(b0 / 32), b0 % 32
    local vt = tree:add(F.ver_type, mpdu(0, 1))
    vt:add(F.version, mpdu(0, 1))
    vt:add(F.ftype, mpdu(0, 1))
    if ver ~= 0 then
        vt:add_proto_expert_info(E.version, "protocol version " .. ver .. " (this dissector knows 0)")
        tree:add(F.body, mpdu(1))
        return string.format("version %d frame, not decoded", ver)
    end
    local h = {
        flags = mpdu(1, 1):uint(),
        dst = mpdu(4, 2):le_uint(),
        src = mpdu(6, 2):le_uint(),
        dur = mpdu(8, 2):le_uint(),
    }
    local fl = tree:add(F.flags, mpdu(1, 1))
    local names = {}
    for _, nb in ipairs({ { 0x01, "RETRY" }, { 0x02, "MORE_FRAG" }, { 0x04, "NO_ACK" },
                          { 0x08, "RDG" }, { 0x10, "CALLSIGN" }, { 0x20, "AUTH" },
                          { 0x40, "AGG" }, { 0x80, "BA_REQ" } }) do
        if bit(h.flags, nb[1]) then names[#names + 1] = nb[2] end
    end
    fl:append_text(" (" .. (#names > 0 and table.concat(names, ", ") or "none") .. ")")
    for _, f in ipairs({ F.f_retry, F.f_more, F.f_noack, F.f_mdata, F.f_cs,
                         F.f_auth, F.f_agg, F.f_bareq }) do
        fl:add(f, mpdu(1, 1))
    end
    if bit(h.flags, 0x01) then fl:add_proto_expert_info(E.retry) end
    if h.flags >= 0x40 and ftype ~= 0 then
        fl:add_proto_expert_info(E.reserved, "the flags AGG and BA_REQ are for DATA frames only")
    end
    if bit(h.flags, 0x20) then
        fl:add_proto_expert_info(E.reserved, "AUTH flag: trailer not defined yet, a station drops this frame "
                                 .. "(signed frames use the AUTH TLV and do not set this flag)")
    end
    tree:add_le(F.netid, mpdu(2, 2))
    tree:add_le(F.dst, mpdu(4, 2)):append_text(h.dst == 0xFFFF and " (broadcast)" or "")
    tree:add_le(F.src, mpdu(6, 2))
    tree:add_le(F.addr, mpdu(4, 2)):set_hidden()
    tree:add_le(F.addr, mpdu(6, 2)):set_hidden()
    local a, b = math.min(h.src, h.dst), math.max(h.src, h.dst)
    tree:add(F.conv, mpdu(4, 4), hex16(a) .. "-" .. hex16(b)):set_generated()
    local nav_us = h.dur * 100
    tree:add_le(F.duration, mpdu(8, 2)):append_text(" (" .. nav_str(nav_us) .. ")")
    tree:add(F.nav, mpdu(8, 2), nav_us):set_generated():append_text(
        " (" .. nav_str(nav_us) .. ")")

    -- callsign field at the end
    local body_end = len
    local cs
    if bit(h.flags, 0x10) then
        if len < HDR_LEN + CS_LEN then
            tree:add_proto_expert_info(E.malformed, "CALLSIGN flag set, frame too short for the field")
        else
            body_end = len - CS_LEN
        end
    end

    local tname = type_names[ftype]
    local info
    if ftype == 0 then
        info = dissect_data(mpdu, body_end, pinfo, tree, root, h, ctx)
    elseif ftype == 1 then
        info = dissect_ack(mpdu, body_end, tree, h)
    elseif ftype == 2 then
        info = string.format("RTS %s → %s NAV %s", addr_str(h.src), addr_str(h.dst), nav_str(nav_us))
        if body_end > 10 then tree:add_proto_expert_info(E.malformed, "extra bytes after the RTS") end
    elseif ftype == 3 then
        if body_end < 11 then
            tree:add_proto_expert_info(E.malformed, "CTS shorter than 11 bytes")
            info = "CTS (malformed)"
        else
            info = string.format("CTS → %s NAV %s %s", addr_str(h.dst), nav_str(nav_us),
                                 snr_byte(tree, mpdu(10, 1), F.cts_snr))
        end
    elseif ftype == 9 then
        info = dissect_ba(mpdu, body_end, tree, h)
    elseif ftype == 10 then
        info = dissect_bar(mpdu, body_end, tree, h, nav_us)
    elseif type_mgmt[ftype] then
        info = dissect_mgmt(mpdu, body_end, pinfo, tree, h, ftype, ctx)
    else
        tree:add_proto_expert_info(E.reserved, "frame type " .. ftype .. " is reserved")
        if body_end > HDR_LEN then tree:add(F.body, mpdu(HDR_LEN, body_end - HDR_LEN)) end
        info = string.format("%s (reserved type %d) %s → %s", tname or "reserved", ftype,
                             addr_str(h.src), addr_str(h.dst))
    end

    if body_end < len then
        local r = mpdu(body_end, CS_LEN)
        local ok
        cs, ok = callsign_unpack(r)
        local ct = tree:add(F.cs_field, r)
        ct:set_text("Callsign field: " .. cs)
        ct:add(F.callsign, r, cs)
        if not ok then
            ct:add_proto_expert_info(E.malformed, "callsign field longer than 16 characters")
        end
        info = info .. " [" .. cs .. "]"
    end
    tree:append_text(string.format(", %s, %s → %s", type_vs[ftype], addr_str(h.src),
                                   addr_str(h.dst)))
    if bit(h.flags, 0x01) then info = info .. " [retry]" end
    return info
end

-- ------------------------------------------------- pseudo-header

local function dissect_ph(tvb, pinfo, root)
    local tree = root:add(F.ph, tvb(0, math.min(tvb:len(), PH_MIN_LEN)))
    tree:set_text("FART monitor header")
    if tvb:len() < 8 or tvb(0, 4):string() ~= "FART" then
        tree:add_proto_expert_info(E.ph, "no FART magic")
        return nil
    end
    tree:add(F.ph_magic, tvb(0, 4))
    local ver = tvb(4, 1):uint()
    local hlen = tvb(5, 1):uint()
    tree:add(F.ph_version, tvb(4, 1))
    tree:add(F.ph_len, tvb(5, 1))
    if ver ~= 1 then
        tree:add_proto_expert_info(E.ph, "unknown header version " .. ver)
    end
    if hlen < PH_MIN_LEN or hlen > tvb:len() then
        tree:add_proto_expert_info(E.ph, "bad header length " .. hlen)
        return nil
    end
    local flags = tvb(8, 2):le_uint()
    local ctx = {
        dir = tvb(6, 1):uint(),
        crc_ok = bit(flags, 0x0001),
        sim = bit(flags, 0x0040),
        station = tvb(10, 2):le_uint(),
        mpdu_len = tvb(12, 2):le_uint(),
        auth = tvb(14, 1):uint(),
        hlen = hlen,
    }
    tree:add(F.dir, tvb(6, 1))
    tree:add(F.phy_id, tvb(7, 1))
    local ft = tree:add_le(F.ph_flags, tvb(8, 2))
    for _, f in ipairs({ F.crc_ok, F.rssi_valid, F.snr_valid, F.evm_valid,
                         F.cfo_valid, F.start_est, F.sim }) do
        ft:add_le(f, tvb(8, 2))
    end
    if not ctx.crc_ok then ft:add_proto_expert_info(E.crc) end
    tree:add_le(F.station, tvb(10, 2))
    local ml = tree:add_le(F.mpdu_len, tvb(12, 2))
    if ctx.mpdu_len ~= tvb:len() - hlen then
        ml:add_proto_expert_info(E.ph, string.format("%d MPDU bytes follow, header says %d",
                                                     tvb:len() - hlen, ctx.mpdu_len))
    end
    -- The verdict of the station about the signature. Wireshark does not
    -- check it.
    local at = tree:add(F.ph_auth, tvb(14, 1))
    if ctx.dir == 1 then
        at:append_text(" (TX record)")
        if ctx.auth ~= 0 then
            at:add_proto_expert_info(E.ph, "a TX record has no signature check, the byte must be 0")
        end
    elseif ctx.auth ~= 0 then
        at:append_text(" (decided by the capturing station, not by Wireshark)")
        if ctx.auth == 4 then
            at:add_proto_expert_info(E.bad_sig)
        elseif ctx.auth == 5 then
            at:add_proto_expert_info(E.denied)
        elseif ctx.auth == 6 then
            at:add_proto_expert_info(E.replay)
        elseif rx_auth_names[ctx.auth] == nil then
            at:add_proto_expert_info(E.reserved, "unknown signature check state " .. ctx.auth)
        end
    end
    tree:add(F.ph_res, tvb(15, 1))
    local rec = tvb(16, 4):le_uint()
    tree:add_le(F.rec_seq, tvb(16, 4))
    -- lost datagrams: a gap in the record numbers of one monitor. The
    -- counter belongs to the monitor (one UDP socket), not to the station:
    -- fart-macsim sends the records of all its stations from one socket.
    if not pinfo.visited then
        local key = tostring(pinfo.src) .. ":" .. tostring(pinfo.src_port)
        local last = last_rec[key]
        if last and rec > last + 1 then
            finfo["gap" .. pinfo.number] = rec - last - 1
        end
        last_rec[key] = rec
    end
    local gap = finfo["gap" .. pinfo.number]
    if gap then
        tree:add_proto_expert_info(E.gap, gap .. " monitor record(s) lost before this one")
    end
    local rate = tvb(20, 4):le_uint()
    tree:add_le(F.rate, tvb(20, 4))
    local s0, s1 = tvb(24, 8):le_uint64(), tvb(32, 8):le_uint64()
    tree:add_le(F.s_start, tvb(24, 8))
    tree:add_le(F.s_end, tvb(32, 8))
    if rate > 0 then
        tree:add(F.radio_time, tvb(24, 8), s0:tonumber() / rate):set_generated()
        tree:add(F.air_us, tvb(24, 16), (s1 - s0):tonumber() * 1e6 / rate):set_generated()
    end
    local t = tvb(40, 8):le_uint64()
    local secs = (t / 1000000000):tonumber()
    local nsec = (t % 1000000000):tonumber()
    if ctx.sim then
        tree:add(F.time_sim, tvb(40, 8), NSTime.new(secs, nsec))
    else
        tree:add(F.time_abs, tvb(40, 8), NSTime.new(secs, nsec))
    end
    local meas = {
        { F.rssi, 48, 0x0002, "RSSI" }, { F.snr, 52, 0x0004, "SNR" },
        { F.evm, 56, 0x0008, "EVM" }, { F.cfo, 60, 0x0010, "CFO" },
    }
    for _, m in ipairs(meas) do
        local it = tree:add_le(m[1], tvb(m[2], 4))
        if not bit(flags, m[3]) then
            it:append_text(ctx.sim and " (not measured: frame-level simulator)"
                                    or " (not measured)")
        end
    end
    local verdict = ""
    if ctx.dir == 0 and ctx.auth ~= 0 then
        verdict = ", signature check: " .. (rx_auth_info[ctx.auth] or tostring(ctx.auth))
    end
    tree:set_text(string.format("FART monitor header, %s at station %s%s%s%s",
                                dir_names[ctx.dir] or "?", hex16(ctx.station),
                                ctx.crc_ok and "" or ", CRC FAILED",
                                ctx.sim and ", simulated" or "", verdict))
    tree:set_len(hlen)
    return ctx
end

-- ----------------------------------------------------------- main

function fart.dissector(tvb, pinfo, root)
    if tvb:len() < 8 or tvb(0, 4):string() ~= "FART" then return 0 end
    pinfo.cols.protocol = "FART"
    pinfo.cols.info:clear()
    local ctx = dissect_ph(tvb, pinfo, root)
    if ctx == nil then
        pinfo.cols.info = "FART monitor record with a bad header"
        return tvb:len()
    end
    pinfo.p2p_dir = ctx.dir == 1 and P2P_DIR_SENT or P2P_DIR_RECV
    if tvb:len() <= ctx.hlen then
        root:add_proto_expert_info(E.malformed, "no MPDU after the monitor header")
        pinfo.cols.info = "FART monitor record without an MPDU"
        return tvb:len()
    end
    local mpdu = tvb(ctx.hlen):tvb()
    local info = dissect_mac(mpdu, pinfo, root, ctx)
    local prefix = (ctx.dir == 1 and "TX " or "RX ")
    if not ctx.crc_ok then
        prefix = prefix .. "[CRC error] "
    end
    pinfo.cols.info = prefix .. info
    if ctx.handoff then
        pinfo.cols.info:append(" | ")
        pinfo.cols.info:fence()
        ctx.handoff()
    end
    return tvb:len()
end

-- ---------------------------------------------------- registration

local udp_table = DissectorTable.get("udp.port")
local current_port = fart.prefs.udp_port
udp_table:add(current_port, fart)

function fart.prefs_changed()
    if fart.prefs.udp_port ~= current_port then
        udp_table:remove(current_port, fart)
        current_port = fart.prefs.udp_port
        udp_table:add(current_port, fart)
    end
end

-- Records on another port: the magic "FART" + version 1 finds them.
-- "Decode As... FART" also works for any UDP port.
local function heuristic(tvb, pinfo, root)
    if tvb:len() < PH_MIN_LEN or tvb(0, 4):string() ~= "FART" or tvb(4, 1):uint() ~= 1 then
        return false
    end
    fart.dissector(tvb, pinfo, root)
    return true
end
fart:register_heuristic("udp", heuristic)
