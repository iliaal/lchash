--TEST--
LcHash retains a referenced assignment value while converting the key
--EXTENSIONS--
lchash
--FILE--
<?php
$lc = new LcHash(8);
$value = str_repeat('v', 80);
$alias =& $value;
$key = new class {
    public function __toString(): string {
        unset($GLOBALS['value'], $GLOBALS['alias']);
        return 'key';
    }
};
$lc[$key] = $value;
var_dump($lc['key'] === str_repeat('v', 80));

foreach (['', 'throws'] as $result) {
    $value = new class {
        public function __toString(): string { return 'value'; }
        public function __destruct() { echo "value released\n"; }
    };
    $alias =& $value;
    $key = new class($result) {
        private $result;
        public function __construct($result) { $this->result = $result; }
        public function __toString(): string {
            unset($GLOBALS['value'], $GLOBALS['alias']);
            if ($this->result === 'throws') throw new Exception('key conversion failed');
            return $this->result;
        }
    };
    try {
        $lc[$key] = $value;
    } catch (Throwable $e) {
        echo $e->getMessage(), "\n";
    }
}
?>
--EXPECT--
bool(true)
value released
LcHash key must not be empty
value released
key conversion failed
