--TEST--
swow_iopoll: the backend cases map to the loop mechanisms
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

/* The core has six backend cases. AIX polls with a mechanism that is not part
 * of the core enumeration, so it is carried as one extra case after them */
$names = array_map(static fn(Io\Poll\Backend $backend): string => $backend->name,
    Io\Poll\Backend::cases());
echo 'cases=' . implode(',', $names) . "\n";
echo 'core_cases=' . implode(',', array_slice($names, 0, 6)) . "\n";
echo 'extra_cases=' . implode(',', array_slice($names, 6)) . "\n";

/* Auto and Poll are portable and the mechanism the loop polls with on this
 * platform is available. Every other case must report that it is not,
 * including the two extra ones on a platform that does not use them */
$native = match (PHP_OS_FAMILY) {
    'Windows' => 'WSAPoll',
    'Darwin', 'BSD' => 'Kqueue',
    'Solaris' => 'EventPorts',
    'AIX' => 'Pollset',
    default => 'Epoll',
};
$expected_available = ['Auto', 'Poll', $native];
sort($expected_available);

$actual_available = array_map(static fn(Io\Poll\Backend $backend): string => $backend->name,
    Io\Poll\Backend::getAvailableBackends());
sort($actual_available);
echo 'available_matches=' . ($actual_available === $expected_available ? 'yes' : 'no') . "\n";

/* Resolve a case by name, which works on the versions without the constant
 * expression syntax for enum cases */
function backend_case(string $name): Io\Poll\Backend
{
    foreach (Io\Poll\Backend::cases() as $case) {
        if ($case->name === $name) {
            return $case;
        }
    }
    throw new RuntimeException("no backend case named {$name}");
}

foreach ($names as $name) {
    $is_native = $name === $native;
    $should_be = in_array($name, ['Auto', 'Poll'], true) || $is_native;
    printf("%s=%s\n", $name, backend_case($name)->isAvailable() === $should_be ? 'ok' : 'wrong');
}

/* Auto resolves to the mechanism of the platform, a named one stays itself */
echo 'auto_resolves_to_native=' .
    ((new Io\Poll\Context())->getBackend()->name === $native ? 'yes' : 'no') . "\n";
echo 'poll_named=' . (new Io\Poll\Context(Io\Poll\Backend::Poll))->getBackend()->name . "\n";
echo 'native_named_is_native=' .
    ((new Io\Poll\Context(backend_case($native)))->getBackend()->name === $native ? 'yes' : 'no')
    . "\n";

?>
--EXPECT--
cases=Auto,Poll,Epoll,Kqueue,EventPorts,WSAPoll,Pollset
core_cases=Auto,Poll,Epoll,Kqueue,EventPorts,WSAPoll
extra_cases=Pollset
available_matches=yes
Auto=ok
Poll=ok
Epoll=ok
Kqueue=ok
EventPorts=ok
WSAPoll=ok
Pollset=ok
auto_resolves_to_native=yes
poll_named=Poll
native_named_is_native=yes
