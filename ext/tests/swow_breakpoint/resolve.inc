<?php

trait BpTrait
{
    public function traitMethod(int $x): int
    {
        $y = $x * 2;
        return $y;
    }
}

class BpBase
{
    public function inherited(int $x): int
    {
        $y = $x + 10;
        return $y;
    }
}

class BpChild extends BpBase
{
    use BpTrait;
}

function bp_make_closure(): Closure
{
    return static function (int $x): int {
        $y = $x - 1;
        return $y;
    };
}

function bp_declare_nested(): void
{
    function bp_nested(int $x): int
    {
        $y = $x * 5;
        return $y;
    }
}

function bp_fact(int $n): int
{
    if ($n <= 1) {
        return 1;
    }
    $r = $n * bp_fact($n - 1);
    return $r;
}
