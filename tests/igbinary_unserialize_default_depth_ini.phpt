--TEST--
igbinary_unserialize takes its default depth limit from igbinary.unserialize_max_depth, not from unserialize_max_depth
--SKIPIF--
<?php if (PHP_VERSION_ID < 70400) { echo "skip unserialize_max_depth ini was added in PHP 7.4"; } ?>
--INI--
unserialize_max_depth=1
igbinary.unserialize_max_depth=2
--FILE--
<?php
$depth2 = [[1]];
$depth3 = [[[1]]];

echo "unserialize() uses unserialize_max_depth\n";
var_dump(@unserialize(serialize($depth2)));

echo "igbinary_unserialize() uses igbinary.unserialize_max_depth\n";
var_dump(igbinary_unserialize(igbinary_serialize($depth2)) === $depth2);
var_dump(igbinary_unserialize(igbinary_serialize($depth3)));

echo "the max_depth option replaces the ini setting\n";
var_dump(igbinary_unserialize(igbinary_serialize($depth3), ['max_depth' => 3]) === $depth3);
var_dump(igbinary_unserialize(igbinary_serialize($depth2), ['max_depth' => 1]));

echo "igbinary.unserialize_max_depth can be changed at run time\n";
ini_set('igbinary.unserialize_max_depth', '3');
var_dump(igbinary_unserialize(igbinary_serialize($depth3)) === $depth3);
?>
--EXPECTF--
unserialize() uses unserialize_max_depth
bool(false)
igbinary_unserialize() uses igbinary.unserialize_max_depth
bool(true)

Warning: igbinary_unserialize(): Maximum depth of 2 exceeded. The depth limit can be changed using the max_depth igbinary_unserialize() option or the igbinary.unserialize_max_depth ini setting in %s on line %d
NULL
the max_depth option replaces the ini setting
bool(true)

Warning: igbinary_unserialize(): Maximum depth of 1 exceeded. The depth limit can be changed using the max_depth igbinary_unserialize() option or the igbinary.unserialize_max_depth ini setting in %s on line %d
NULL
igbinary.unserialize_max_depth can be changed at run time
bool(true)
