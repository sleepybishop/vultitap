#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'verified helper transfer and deployment' => sub {
    run_prog('python3', '-B', 't/transfer_smoke.py',
             build_bin('vultitap-host'), build_bin('vultitap-admin'),
             build_bin('vultitap-client'), build_bin('vultitap-test-app'));
    pass('transfer_smoke.py passed');
};

done_testing;
