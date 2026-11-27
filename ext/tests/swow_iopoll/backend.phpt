--TEST--
swow_iopoll: the backend reports the libuv mechanism and refuses edge triggering
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$backends = Io\Poll\Backend::getAvailableBackends();
$names = array_map(static fn(Io\Poll\Backend $b): string => $b->name, $backends);
sort($names);
echo 'available=' . implode(',', $names) . "\n";
echo 'auto_available=' . (Io\Poll\Backend::Auto->isAvailable() ? 'yes' : 'no') . "\n";

/* poll is the portable fallback, so it is always available */
echo 'poll_available=' . (Io\Poll\Backend::Poll->isAvailable() ? 'yes' : 'no') . "\n";

$context = new Io\Poll\Context();
$backend = $context->getBackend();
echo 'not_auto=' . ($backend !== Io\Poll\Backend::Auto ? 'yes' : 'no') . "\n";

/* a named backend is reported back as given, Auto is not */
echo 'poll_named=' . (new Io\Poll\Context(Io\Poll\Backend::Poll))->getBackend()->name . "\n";

/* the mechanism the loop polls with differs per platform */
$native = match (PHP_OS_FAMILY) {
    'Windows' => Io\Poll\Backend::WSAPoll,
    'Darwin', 'BSD' => Io\Poll\Backend::Kqueue,
    'Solaris' => Io\Poll\Backend::EventPorts,
    'Linux' => Io\Poll\Backend::Epoll,
    'AIX' => Io\Poll\Backend::Pollset,
    default => match (php_uname('s')) {
        'OS/390' => Io\Poll\Backend::Epoll,
        'MVS' => Io\Poll\Backend::Epoll,
        default => Io\Poll\Backend::Poll,
    },
};
echo 'native=' . $native->name . "\n";
echo 'native_available=' . ($native->isAvailable() ? 'yes' : 'no') . "\n";
echo 'native_resolved=' . (new Io\Poll\Context())->getBackend()->name . "\n";
echo 'native_named=' . (new Io\Poll\Context($native))->getBackend()->name . "\n";

/* libuv does not expose edge triggering */
echo 'et_supported=' . ($backend->supportsEdgeTriggering() ? 'yes' : 'no') . "\n";

[$read, $write] = createSocketPair();
try {
    $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read, Io\Poll\Event::EdgeTriggered], null);
    echo "et_add=accepted\n";
} catch (Io\Poll\FailedHandleAddException $e) {
    echo "et_add=refused\n";
}

?>
--EXPECTF--
available=%s
auto_available=yes
poll_available=yes
not_auto=yes
poll_named=Poll
native=%s
native_available=yes
native_resolved=%s
native_named=%s
et_supported=no
et_add=refused
