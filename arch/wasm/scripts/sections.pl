#!/usr/bin/env perl

use strict;
use warnings;

# Keep this list in sync with init_sections() in arch/wasm/kernel/sections.c.
my %keep = map { $_ => 1 } qw(
    .initcallearly.init
    .initcall0.init .initcall0s.init
    .initcall1.init .initcall1s.init
    .initcall2.init .initcall2s.init
    .initcall3.init .initcall3s.init
    .initcall4.init .initcall4s.init
    .initcall5.init .initcall5s.init
    .initcallrootfs.init
    .initcall6.init .initcall6s.init
    .initcall7.init .initcall7s.init

    __param
    __modver
    .note.Linux
    .builtin_fw
    .con_initcall.init
    .init.setup
    .data.once

    .data..percpu..first
    .data..percpu..page_aligned
    .data..percpu..read_mostly
    .data..percpu
    .data..percpu..shared_aligned
);

while (<>) {
    last if /func \$__wasm_init_memory/;
}

my @sections;
my @stack;
my ($rodata_start, $rodata_end, $rodata_next);
while (<>) {
    last if /^\s*data\.drop\b/;

    if (/i32\.const (\d+)/) {
        push @stack, $1;
        next;
    }

    if (/memory\.init \$(.+)/) {
        if (scalar(@stack) < 3) {
            die "not a simple init: $1\n";
        }

        my ($addr, $idx, $size) = @stack[-3..-1];
        @stack = ();

        my $name = $1;
        die "multi-memory is not supported" if $idx != 0;

        # wasm-ld places the segments of all .rodata sections before any other.
        # Report them as one, which must not contain anything that can change.
        if ($name =~ /^\.rodata(\.|$)/) {
            die "$rodata_next is between .rodata sections\n" if $rodata_next;
            $rodata_start //= $addr;
            $rodata_end = $addr + $size;
            next;
        }
        $rodata_next //= $name if defined $rodata_start;

        if ($keep{$name}) {
            push @sections, sprintf('  "%s": [%d, %d]', $name, $addr, $size);
        }
    }
}

die "no .rodata\n" unless defined $rodata_start;
push @sections, sprintf('  ".rodata": [%d, %d]', $rodata_start, $rodata_end - $rodata_start);

print "{\n", join(",\n", @sections), "\n}\n";
