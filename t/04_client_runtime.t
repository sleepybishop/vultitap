#!/usr/bin/env perl
use strict;
use warnings;
use File::Temp qw(tempdir);
use Test::More;
use t::Util;

clean_vultitap_env();

subtest 'input heartbeat and camera recovery' => sub {
    run_prog(build_bin('input-heartbeat-test'));
    run_prog(build_bin('camera-recovery-test'));
    pass('input heartbeat and camera recovery passed');
};

subtest 'client recovery' => sub {
    run_prog(build_bin('client-recovery-test'));
    pass('client-recovery-test passed');
};

subtest 'client runtime' => sub {
    my $dir = tempdir(CLEANUP => 1);
    my ($crt, $key) = make_loopback_cert($dir, 'Vultitap runtime');
    run_prog(build_bin('client-runtime-test'), $crt, $key);
    pass('client-runtime-test passed');
};

done_testing;
