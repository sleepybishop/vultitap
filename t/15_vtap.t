#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

my $pack = build_bin('vultitap-pack');
my $vtest = build_bin('vtap-test');
plan skip_all => 'vtap binaries not built' unless -x $pack && -x $vtest;

subtest 'vtap unit tests and packer cli' => sub {
    run_prog($vtest);
    run_prog($pack, '--help');
    pass('vtap unit and cli passed');
};

done_testing;
