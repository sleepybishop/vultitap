#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

my $mode = $ENV{VULTITAP_TEST_MULTICAST_MODE} || 'all';

if ($mode eq 'all' || $mode eq 'host') {
    my $mtest = build_bin('multicast-test');
    if (-x $mtest) {
        subtest 'native and fallback multicast delivery' => sub {
            run_prog('python3', '-B', 't/multicast_test.py',
                     $mtest, build_bin('vultitap-host'));
            pass('multicast_test.py passed');
        };
    } else {
        plan skip_all => "$mtest not built" if $mode eq 'host';
    }
}

if ($mode eq 'all' || $mode eq 'client') {
    my $client = build_bin('vultitap-client');
    if (-x $client) {
        subtest 'ssm multicast client smoke' => sub {
            run_prog('python3', '-B', 't/multicast_smoke.py',
                     build_bin('vultitap-host'), $client);
            pass('multicast_smoke.py passed');
        };
    } else {
        plan skip_all => "$client not built" if $mode eq 'client';
    }
}

done_testing;
