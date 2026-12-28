--TEST--
LcHash retains the assignment key while converting the value
--EXTENSIONS--
lchash
--FILE--
<?php
$lc = new LcHash(1);
$key = str_repeat('k', 80);
$value = new class {
    public function __toString(): string {
        global $key;
        $key = str_repeat('x', 80);
        return 'value';
    }
};
$lc[$key] = $value;
var_dump($lc[str_repeat('k', 80)]);
var_dump($lc[str_repeat('x', 80)]);

$key = str_repeat('k', 80);
$lc[$key] = $value;
var_dump($lc[str_repeat('k', 80)]);

$key = str_repeat('z', 80);
try {
    $lc[$key] = $value;
} catch (Error $e) {
    echo $e->getMessage(), "\n";
}
var_dump($lc[str_repeat('z', 80)]);

$key = str_repeat('k', 80);
try {
    $lc[$key] = new class {
        public function __toString(): string {
            global $key;
            $key = null;
            throw new Exception('conversion failed');
        }
    };
} catch (Exception $e) {
    echo $e->getMessage(), "\n";
}
var_dump($lc[str_repeat('k', 80)]);
?>
--EXPECT--
string(5) "value"
NULL
string(5) "value"
LcHash at capacity (1 entries)
NULL
conversion failed
string(5) "value"
