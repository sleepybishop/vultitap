#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'host startup and local control framing' => sub {
    run_prog('python3', '-B', 't/host_startup.py',
             build_bin('vultitap-host'), build_bin('vultitap-admin'));
    pass('host_startup.py passed');
};

done_testing;
