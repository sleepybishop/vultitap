#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'launcher run-here local device flow' => sub {
    run_prog('python3', '-B', 't/run_here_smoke.py',
             build_bin('vultitap'), build_bin('vultitap-host'),
             build_bin('vultitap-admin'), build_bin('vultitap-test-app'));
    pass('run_here_smoke.py passed');
};

done_testing;
