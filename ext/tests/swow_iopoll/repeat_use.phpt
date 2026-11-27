--TEST--
swow_iopoll: the classes work in every request
--INI--
swow.closure_serializer=1
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

/* The enum cases belong to the request that created them, so the extension must
 * not keep them between requests. Each probe below is a complete request
 * lifetime, and none may inherit anything from the previous one. */
$probe = __DIR__ . '/repeat_use.inc';

function run_probe(string $probe): string
{
    $output = '';
    php_proc_with_swow([$probe], static function ($proc, $pipes) use (&$output): void {
        $output = trim((string) stream_get_contents($pipes[1]));
        $errors = trim((string) stream_get_contents($pipes[2]));
        if ($errors !== '') {
            $output .= ' errors:' . $errors;
        }
        foreach ($pipes as $pipe) {
            if (is_resource($pipe)) {
                fclose($pipe);
            }
        }
    });

    return $output;
}

/* a separate process is a separate request */
for ($i = 1; $i <= 3; $i++) {
    $out = run_probe($probe);
    echo 'process' . $i . '=' . ($out === 'ok' ? 'ok' : 'fail:' . $out) . "\n";
}

/* a thread on a ZTS build runs a request of its own inside this process; its
 * globals are fresh, so this is the case where a kept case object would break */
$hasThreads = PHP_ZTS && class_exists(Swow\Thread::class);
if ($hasThreads) {
    for ($i = 1; $i <= 3; $i++) {
        $thread = new Swow\Thread(static function () use ($probe): void {
            ob_start();
            require $probe;
            $out = (string) ob_get_clean();
            if ($out !== 'ok') {
                throw new RuntimeException('probe returned ' . $out);
            }
        });
        $thread->start();
        $thread->wait();
    }
}
echo 'threads=' . ($hasThreads ? 'ok' : 'skipped') . "\n";

?>
--EXPECTF--
process1=ok
process2=ok
process3=ok
threads=%s
