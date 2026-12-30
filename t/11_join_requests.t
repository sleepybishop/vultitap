#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'isolated join request port and approval flow' => sub {
    run_prog('python3', '-B', 't/join_request_smoke.py',
             build_bin('vultitap'), build_bin('vultitap-host'),
             build_bin('vultitap-admin'), build_bin('vultitap-client'),
             build_bin('vultitap-test-app'));
    pass('join_request_smoke.py passed');
};

done_testing;
