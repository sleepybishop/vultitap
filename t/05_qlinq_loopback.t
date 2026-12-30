#!/usr/bin/env perl
use strict;
use warnings;
use Cwd qw(abs_path);
use File::Temp qw(tempdir);
use Test::More;
use t::Util;

clean_vultitap_env();

subtest 'qlinq loopback' => sub {
    my $dir = tempdir(CLEANUP => 1);
    my ($crt, $key) = make_loopback_cert($dir, 'Vultitap loopback');
    my $ipc = abs_path(build_bin('ipc-test'));
    symlink($ipc, "$dir/partial") or die "symlink failed: $!";
    run_prog(build_bin('qlinq-loopback'), $crt, $key, "$dir/partial");
    pass('qlinq-loopback passed');
};

done_testing;
