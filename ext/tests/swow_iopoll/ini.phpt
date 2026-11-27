--TEST--
swow_iopoll: the takeover is controlled by its ini setting
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!class_exists('Io\Poll\Context'), 'Io\Poll is not available');
skip_if(PHP_VERSION_ID < 80600, 'the core classes only exist from PHP 8.6 on');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

echo 'default=' . ini_get('swow.async_iopoll') . "\n";
echo 'loaded=' . (class_exists('Io\Poll\Context', false) ? 'yes' : 'no') . "\n";

/* the ini entry belongs to swow */
$all = ini_get_all('swow');
echo 'entry=' . (isset($all['swow.async_iopoll']) ? 'yes' : 'no') . "\n";

$args = getenv('TEST_PHP_EXTRA_ARGS') ?: getenv('TEST_PHP_ARGS') ?: '';
if (!str_contains($args, 'extension=')) {
    echo "child=skipped\n";
} else {
    /* the takeover refuses a user handle with a fatal error, as the core does,
     * so the check runs in a child process */
    $code = <<<'PHP'
try {
    eval('class SwowIopollFakeHandle implements Io\Poll\Handle {}');
    echo 'handle=accepted';
} catch (Error $e) {
    echo 'handle=refused';
}
PHP;
    $out = shell_exec(
        escapeshellarg(PHP_BINARY) . ' -n ' . $args . ' -r ' . escapeshellarg($code) . ' 2>&1'
    );
    echo 'on_handle=' . (str_contains((string) $out, 'cannot be implemented by user classes') ? 'refused' : 'other') . "\n";

    /* with the setting off the core classes stay in place */
    $code = <<<'PHP'
$r = new ReflectionClass('Io\Poll\Context');
echo $r->isInternal() ? 'internal' : 'user';
PHP;
    $out = shell_exec(
        escapeshellarg(PHP_BINARY) . ' -n ' . $args .
        ' -d swow.async_iopoll=Off -r ' . escapeshellarg($code) . ' 2>&1'
    );
    echo 'off_context=' . trim((string) $out) . "\n";
}

?>
--EXPECTF--
default=On
loaded=yes
entry=yes
on_handle=refused
off_context=internal
