--TEST--
swow_iopoll: the argument checks the core performs
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

function attempt(string $label, callable $action): void
{
    try {
        $action();
        echo $label . '=none' . "\n";
    } catch (Throwable $e) {
        echo $label . '=' . $e::class . "\n";
    }
}

/* maxEvents is an int parameter, so the core caps it at INT_MAX rather than
 * accepting any zend_long */
attempt('max_events_int_max', static function (): void {
    $context = new Io\Poll\Context();
    $context->wait(Time\Duration::fromMilliseconds(10), PHP_INT_MAX);
});
attempt('max_events_negative', static function (): void {
    $context = new Io\Poll\Context();
    $context->wait(Time\Duration::fromMilliseconds(10), -1);
});
attempt('max_events_zero', static function (): void {
    $context = new Io\Poll\Context();
    $context->wait(Time\Duration::fromMilliseconds(10), 0);
});

/* A backend that this platform does not provide is refused, while the two that
 * are always usable are accepted */
attempt('backend_unavailable', static fn() => new Io\Poll\Context(
    PHP_OS_FAMILY === 'Windows' ? Io\Poll\Backend::Epoll : Io\Poll\Backend::WSAPoll));
attempt('backend_auto', static fn() => new Io\Poll\Context(Io\Poll\Backend::Auto));

/* A descriptor the loop can not watch is still a handle; see non_socket_fd for
 * the events it reports */
$memory = fopen('php://memory', 'r');
attempt('no_descriptor_construct', static function () use ($memory): void {
    $handle = new StreamPollHandle($memory);
    echo 'no_descriptor_is_valid=' . ($handle->isValid() ? 'yes' : 'no') . "\n";
    throw new RuntimeException('constructed');
});
attempt('no_descriptor_add', static function () use ($memory): void {
    $context = new Io\Poll\Context();
    $context->add(new StreamPollHandle($memory), [Io\Poll\Event::Read], null);
});

?>
--EXPECTF--
max_events_int_max=ValueError
max_events_negative=ValueError
max_events_zero=ValueError
backend_unavailable=Io\Poll\BackendUnavailableException
backend_auto=none
no_descriptor_is_valid=yes
no_descriptor_construct=RuntimeException

Warning: Io\Poll\Context::add(): Cannot represent a stream of type MEMORY as a %s descriptor in %s on line %d
no_descriptor_add=Io\Poll\InvalidHandleException
