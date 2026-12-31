#!/usr/bin/env perl
use strict;
use warnings;
use Test::More;
use t::Util;

subtest 'app runner' => sub {
    run_prog(build_bin('app-runner-test'));
    pass('app-runner-test passed');
};

subtest 'av sync' => sub {
    run_prog(build_bin('av-sync-test'));
    pass('av-sync-test passed');
};

subtest 'output pacing' => sub {
    run_prog(build_bin('output-pacing-test'));
    pass('output-pacing-test passed');
};

subtest 'session switch' => sub {
    run_prog(build_bin('session-switch'));
    pass('session-switch passed');
};

subtest 'ipc check' => sub {
    run_prog(build_bin('ipc-test'), 'check');
    pass('ipc-test check passed');
};

subtest 'audio scheduling under backpressure' => sub {
    run_prog(build_bin('ipc-audio-scheduler-test'));
    pass('audio, latest samples and catalog updates made progress');
};

subtest 'helper camera recovery' => sub {
    run_prog(build_bin('ipc-helper-recovery-test'));
    pass('callback rejection waits for a new keyframe');
};

done_testing;
