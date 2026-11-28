<?php

function bp_sum(int $n): int
{
    $sum = 0;
    for ($i = 0; $i < $n; $i++) {
        $sum += $i;
    }
    return $sum;
}

function bp_outer(int $n): int
{
    $a = bp_sum($n);
    $b = $a * 2;
    return $b;
}

function bp_gen(): Generator
{
    $x = yield 1;
    $y = yield $x + 1;
    return $y;
}

function bp_throw(string $message): void
{
    throw new UnexpectedValueException($message);
}

function bp_sleepy(int $id, array &$log): void
{
    $log[] = "start {$id}";
    usleep(2000);
    $log[] = "end {$id}";
}

class BpService
{
    public int $calls = 0;

    public function handle(int $x): int
    {
        $this->calls++;
        return $x + 1;
    }
}
