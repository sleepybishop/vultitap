#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

my $client = build_bin('vultitap-client');
plan skip_all => "$client not built" unless -x $client;

subtest 'client symbol isolation' => sub {
    my $nm = $ENV{NM} || 'nm';
    run_prog('sh', 't/client_deps.sh', $nm,
             $client, build_bin('libvultitap-client.a'));
    pass('client_deps.sh passed');
};

subtest 'sdl3 dummy client smoke' => sub {
    my @args = ('python3', '-B', 't/client_smoke.py',
                build_bin('vultitap-host'), $client);
    push @args, '--codecs' if $ENV{VULTITAP_TEST_CODECS};
    run_prog(@args);
    pass('client_smoke.py passed');
};

done_testing;
