--TEST--
swow_channel_selector: Selector::commit must reject re-entrant push/pop during response and request destructor cleanup
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Channel;
use Swow\Selector;

class SelectorDestructorGuard
{
    public Selector $selector;
    public Channel $channel;
    /** @var array<int, string> */
    public array $errors = [];

    public function __construct(Selector $selector, Channel $channel)
    {
        $this->selector = $selector;
        $this->channel = $channel;
    }

    public function __destruct()
    {
        for ($i = 0; $i < 10; $i++) {
            try {
                $this->selector->push($this->channel, $i);
            } catch (Error $e) {
                $this->errors[] = $e->getMessage();
                break;
            }
        }
    }
}

// 1. Releasing previous un-fetched selector->z_data during commit() must still see selector->committing === true
$selector = new Selector();
$chPop = new Channel(1);
$chNext = new Channel(1);
$spare = new Channel(8);

$respGuard = new SelectorDestructorGuard($selector, $spare);
$respErrors = &$respGuard->errors;
$chPop->push($respGuard);
unset($respGuard);

Assert::same($selector->pop($chPop)->commit(), $chPop);
$chNext->push('next');
Assert::same($selector->pop($chNext)->commit(), $chNext);
Assert::same($selector->fetch(), 'next');
Assert::same(count($respErrors), 1);

// 2. Releasing queued push requests during commit() must also reject re-entrant push()
$chReady = new Channel(1);
$chBlocked = new Channel(0);
$reqGuard = new SelectorDestructorGuard($selector, $spare);
$reqErrors = &$reqGuard->errors;

$selector->push($chBlocked, $reqGuard)->push($chReady, 'ok');
unset($reqGuard);
Assert::same($selector->commit(), $chReady);
Assert::same($chReady->pop(), 'ok');
Assert::same(count($reqErrors), 1);

echo "Done\n";
?>
--EXPECT--
Done
