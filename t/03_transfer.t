#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'transfer protocol' => sub {
    run_prog(build_bin('transfer-protocol-test'));
    pass('transfer-protocol-test passed');
};

subtest 'transfer sender' => sub {
    run_prog(build_bin('transfer-sender-test'));
    pass('transfer-sender-test passed');
};

subtest 'artifact store' => sub {
    run_prog(build_bin('artifact-store-test'));
    pass('artifact-store-test passed');
};

done_testing;
