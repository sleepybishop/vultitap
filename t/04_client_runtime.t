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

subtest 'independent video retries' => sub {
    run_prog(build_bin('net-video-retry-test'));
    pass('raw video can progress alongside H.264');
};

subtest 'Venus keyframe recovery' => sub {
    my (undef, $out) = run_prog(build_bin('venus-keyframe-test'));
    plan skip_all => 'V4L2 disabled' if $out =~ /V4L2 disabled/;
    pass('refresh request survives a deferred keyframe');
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
