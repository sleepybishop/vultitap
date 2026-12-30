#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'launcher pairing, dispatch, return, and vt1 security' => sub {
    run_prog('python3', '-B', 't/launcher_smoke.py',
             build_bin('vultitap'), build_bin('vultitap-host'),
             build_bin('vultitap-admin'), build_bin('vultitap-client'),
             build_bin('vultitap-test-app'));
    pass('launcher_smoke.py passed');
    run_prog('python3', '-B', 't/launcher_identity_smoke.py',
             build_bin('vultitap'), build_bin('vultitap-host'),
             build_bin('vultitap-admin'));
    pass('launcher leaf continuity passed');
};

done_testing;
