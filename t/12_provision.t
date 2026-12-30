#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'host provisioning, catalog rollback, and display supervision' => sub {
    run_prog('python3', '-B', 't/provision_smoke.py',
             build_bin('vultitap-host'), build_bin('vultitap-admin'),
             build_bin('vultitap-client'), build_bin('vultitap-test-app'));
    pass('provision_smoke.py passed');
};

done_testing;
