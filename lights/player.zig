// The player owns scheduling and controller state. Only the Linux adapter
// touches file descriptors, signals and HID reports outside this module.
const std = @import("std");
const zones = 8;
const stride = 120 * 3;
const Bundle = extern struct {
    fd: c_int,
    leds: u16,
    count: u8,
    off: u8,
    frames: u32,
    refresh: u32,
    period: u64,
};
extern fn change(next: *Bundle) c_int;
extern fn idle() void;
extern fn send_report(report: *const [65]u8) void;
extern fn now_ns() u64;
extern fn wait_until(time: u64) void;
extern fn pread(fd: c_int, buf: [*]u8, count: usize, pos: i64) isize;
extern fn close(fd: c_int) c_int;

const Channel = struct {
    bytes: [stride]u8 = undefined,
    valid: bool = false,

    fn show(self: *Channel, z: u8, rgb: []const u8, force: bool) void {
        const old = self.bytes[0..rgb.len];
        const diff = self.valid and !force;
        if (diff and std.mem.eql(u8, old, rgb)) return;
        var offset: usize = 0;
        while (offset < rgb.len) : (offset += 60) {
            const end = @min(rgb.len, offset + 60);
            const last = end == rgb.len;
            // Only the last packet applies the strip, even if its own pixels match.
            if (diff and !last and std.mem.eql(u8, old[offset..end], rgb[offset..end])) continue;
            var packet = [_]u8{0} ** 65;
            packet[0..5].* = .{ 0xec, 0x40, if (last) z | 0x80 else z, @intCast(offset / 3), @intCast((end - offset) / 3) };
            @memcpy(packet[5..][0 .. end - offset], rgb[offset..end]);
            send_report(&packet);
        }
        @memcpy(old, rgb);
        self.valid = true;
    }
};

const dark = [_]u8{0} ** stride;
fn blank(state: []Channel, b: *const Bundle) void {
    for (state[0..@min(b.count, state.len)], 0..) |*ch, z|
        ch.show(@intCast(z), dark[0 .. b.leds * 3], false);
}

// The C loader checks the declared frame count and exact file size before
// handing us the descriptor. No allocation or parsing on the frame path.
export fn play(b: *Bundle, ports: u8, limit: u64, total: *u64) c_int {
    var channels = [_]Channel{.{}} ** zones;
    const state = channels[0..ports];
    var frame: [zones * stride]u8 = undefined;
    var index: u32 = 0;
    var deadline = now_ns();
    var refresh = true;
    while (true) {
        var next: Bundle = undefined;
        switch (change(&next)) {
            -1 => return 0,
            1 => {
                if (next.count < b.count or next.leds < b.leds) blank(state, b);
                _ = close(b.fd);
                b.* = next;
                index = 0;
                refresh = true;
                deadline = now_ns();
            },
            2 => deadline = now_ns(),
            else => {},
        }
        if (b.off != 0) {
            blank(state, b);
            idle();
            continue;
        }
        const width: usize = b.leds * 3;
        const size = width * b.count;
        if (pread(b.fd, &frame, size, @intCast(16 + size * index)) != size) return 1;
        for (state[0..@min(b.count, ports)], 0..) |*ch, z|
            ch.show(@intCast(z), frame[z * width ..][0..width], refresh or total.* % b.refresh == 0);
        refresh = false;
        total.* += 1;
        index += 1;
        if (index == b.frames) index = 0;
        if (limit != 0) {
            if (total.* >= limit) return 0;
            continue;
        }
        deadline += b.period;
        const now = now_ns();
        if (now > deadline + std.time.ns_per_s) deadline = now;
        wait_until(deadline);
    }
}
