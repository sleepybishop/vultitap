#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'remote shutdown reply drain' => sub {
    run_prog('python3', '-B', 't/shutdown_smoke.py',
             build_bin('vultitap-host'), build_bin('vultitap-admin'));
    pass('shutdown_smoke.py passed');
};

done_testing;
