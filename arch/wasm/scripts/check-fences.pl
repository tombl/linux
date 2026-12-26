#!/usr/bin/env perl
# SPDX-License-Identifier: GPL-2.0
#
# Usage: check-fences.pl BEFORE.wat AFTER.wat
#
# Fail if a function had memory barriers before wasm-opt ran and has none after.
# The totals can't be compared, because wasm-opt inlines and removes functions,
# and merges equal code within one.

use strict;
use warnings;

sub count_fences {
    my ($path) = @_;
    my (%fences, $function);

    open(my $wat, '<', $path) or die "$path: $!\n";
    while (<$wat>) {
        if (/^  \(func \$([^\s)]+)/) {
            $function = $1;
            $fences{$function} = 0;
        } elsif (/^\s+atomic\.fence\b/) {
            $fences{$function}++;
        }
    }
    die "$path: no functions\n" unless %fences;
    return \%fences;
}

die "usage: $0 BEFORE.wat AFTER.wat\n" unless @ARGV == 2;
my ($before, $after) = map { count_fences($_) } @ARGV;

# wasm2wat tells functions of the same name apart with a number, which can
# change when one of them goes away.
my %ambiguous = map { /^(.+)\.\d+$/ ? ($_ => 1, $1 => 1) : () } keys %$before;

my @lost = grep {
    $before->{$_} && !$ambiguous{$_} && exists $after->{$_} && !$after->{$_}
} sort keys %$before;

if (@lost) {
    my $more = @lost > 5 ? ', ...' : '';
    splice(@lost, 5) if $more;
    die "wasm-opt removed the memory barriers from: @lost$more\n";
}
