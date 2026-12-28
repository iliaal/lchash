--TEST--
LcHash retains itself during read, write, isset, empty and unset conversions
--EXTENSIONS--
lchash
--FILE--
<?php
foreach (['read', 'write-key', 'write-value', 'isset', 'empty', 'unset'] as $mode) {
    foreach ([false, true] as $throw) {
        $lc = new LcHash(8);
        if ($mode !== 'write-key' && $mode !== 'write-value') {
            $lc['key'] = 'value';
        }
        $conv = new class($throw) {
            private $throw;
            public function __construct($throw) { $this->throw = $throw; }
            public function __toString(): string {
                $GLOBALS['lc'] = null;
                if ($this->throw) throw new Exception('conversion failed');
                return 'key';
            }
        };
        try {
            switch ($mode) {
                case 'read': var_dump($lc[$conv]); break;
                case 'write-key': $lc[$conv] = 'value'; echo "write-key done\n"; break;
                case 'write-value': $lc['key'] = $conv; echo "write-value done\n"; break;
                case 'isset': var_dump(isset($lc[$conv])); break;
                case 'empty': var_dump(empty($lc[$conv])); break;
                case 'unset': unset($lc[$conv]); echo "unset done\n"; break;
            }
        } catch (Exception $e) {
            echo $e->getMessage(), "\n";
        }
        var_dump($lc);
    }
}
?>
--EXPECT--
string(5) "value"
NULL
conversion failed
NULL
write-key done
NULL
conversion failed
NULL
write-value done
NULL
conversion failed
NULL
bool(true)
NULL
conversion failed
NULL
bool(false)
NULL
conversion failed
NULL
unset done
NULL
conversion failed
NULL
