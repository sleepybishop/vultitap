#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'discovery catalog and intent resolution' => sub {
    run_prog(build_bin('discovery-test'));
    pass('discovery-test passed');
};

subtest 'client ui state and prefs' => sub {
    run_prog(build_bin('client-ui-test'));
    pass('client-ui-test passed');
};

subtest 'intent cli jsonl emission' => sub {
    run_prog('python3', '-B', 't/intent_cli_json.py',
             build_bin('intent-cli-emit-test'));
    pass('intent_cli_json.py passed');
};

subtest 'passthrough video pacing' => sub {
    run_prog(build_bin('passthrough-pacing-test'));
    pass('passthrough-pacing-test passed');
};

done_testing;
