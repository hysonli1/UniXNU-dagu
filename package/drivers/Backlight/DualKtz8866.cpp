/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu panel backlight: two Kinetic KTZ8866 LED drivers, both at I2C slave 0x11,
 * on the QUPv3 wrap1 GENI serial engines the device tree calls qupv3_se11_i2c
 * (chip A, i2c@a8c000, SE3) and qupv3_se9_i2c (chip B, i2c@a84000, SE1). Both
 * share the active-high hardware enable, TLMM 139 (WEST tile). The panel's two
 * LED strings need the same level on both chips, so every set writes both.
 *
 * kBlRemap is the vendor driver's bl_level_remap[] copied verbatim from
 * Xiaomi_Kernel_OpenSource/include/linux/platform_data/dualktz8866.h: a
 * perceptual 0..2047 fader mapped onto the chip's 11-bit DAC code (near the
 * bottom one step moves a single code, near the top it barely moves at all).
 *
 * Nothing else was reprogrammed: the boot loader left the GENI I2C firmware
 * loaded, the engine clocked and its SCL timing set, so this file votes the QUP
 * branches back on, prepares the two engines and moves bytes through their
 * FIFOs, as the SM8550 reference board's backlight does.
 *
 * Who owns which register access, after Wave 1, because that is where the risk went:
 *   - package/_Qcom/clk owns GCC 0x52008. qcomGccVoteSet() is set-only, so this file cannot gate
 *     off a neighbouring serial engine by writing a value it assembled itself, and the vote's
 *     readback is checked instead of assumed.
 *   - package/_Qcom/pinctrl owns the HWEN pad. qcomTlmmConfig() writes ctl[9:0] only, so the
 *     egpio/reserved state above bit 9 survives (the old whole-word write cleared it).
 *   - package/_Qcom/geni owns the transfer. QcomGeniI2cBus is the one poll/quiesce layer, so the
 *     hand-written waitTransfer/quiesce/400 kHz-fallback copies this file used to carry -- and
 *     package/Backlight's own GENI state machine (GeniI2c.{c,h}, deleted in Wave 1) -- are gone:
 *     one transfer is one bounded call. */
#include "DualKtz8866.h"
#include "debug/DebugUtil.h"
/* The three shared authorities this file delegates to (package/_Qcom on the include path; the
 * build that stages these sources passes -I <device>/package/_Qcom -I <device>/package/Common/mmio). */
#include "soc/Qcom/clk/QcomClk.h"
#include "soc/Qcom/geni/QcomGeniI2cBus.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"

#include <IOKit/IOLib.h>

namespace {

/* One register enables every QUP branch on this SoC, and qcomGccVoteSet() is set-only (QcomClk.h
 * R2a): a neighbour's engine cannot be stopped from here.
 *
 * kWrap1BacklightVote is wrap1's four fabric branches (M_AHB, S_AHB, CORE, CORE_2X) plus the two
 * serial engines the chips sit on -- SE1 = i2c@a84000, BIT(23); SE3 = i2c@a8c000, BIT(25) -- which
 * is bit for bit the mask the pre-Wave-1 code passed as DAGU_VOTE_WRAP1_ALL. The static_assert is
 * deliberate: a rename in KonaClkTable.h must not be able to drop one of the six silently. */
constexpr UINT32 kGccVote = QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE;
constexpr UINT32 kWrap1BacklightVote =
    QCOM_GCC_VOTE_WRAP1_FABRIC | QCOM_GCC_VOTE_WRAP1_S1 | QCOM_GCC_VOTE_WRAP1_S3;
static_assert(kWrap1BacklightVote == 0x02BC0000u, "wrap1 backlight vote bits drifted");

/* QUPv3 wrap1 SE3 (chip A) and SE1 (chip B), 0x4000 bytes each. */
constexpr UINT64 kChipBase[2] = {0x00a8c000ull, 0x00a84000ull};
constexpr UINT64 kChipSize = 0x4000;

constexpr UINT32 kHwenTile = QCOM_TLMM_WEST;
constexpr UINT32 kHwenGpio = 139;
constexpr UINT8 kAddress = 0x11;

/* KTZ8866 register map (dualktz8866.h). */
constexpr UINT8 kRegBrtLsb = 0x04;     /* KTZ8866_DISP_BB_LSB, bits 2:0 */
constexpr UINT8 kRegBrtMsb = 0x05;     /* KTZ8866_DISP_BB_MSB, bits 10:3 */
constexpr UINT8 kRegBlEnable = 0x08;   /* KTZ8866_DISP_BL_ENABLE */
constexpr UINT8 kRegFlags = 0x0f;      /* KTZ8866_DISP_FLAGS */
constexpr UINT8 kBlEnableOn = 0x4f;    /* the vendor config: LED1+LED2, no blink, ramp on */
constexpr UINT8 kBlEnableOff = 0x0f;

constexpr UINT32 kMaxLevel = 2047;
/* One polled QcomGeniI2cBus transaction is ~200 us when healthy; this is what a wedged engine
 * gets before the bus cancels it and aborts it. */
constexpr UINT32 kStepTimeoutUs = 20000;
constexpr UINT32 kPowerUpUs = 5000;         /* HWEN to the first register access */

/* The vendor's fader, verbatim. */
static const UINT16 kBlRemap[kMaxLevel + 1] = {
       0,   17,   17,   31,   40,   54,  107,  132,  163,  186,  213,  222,  241,  260,  279,  300,
     321,  330,  349,  365,  379,  395,  408,  419,  430,  440,  449,  458,  466,  485,  507,  525,
     540,  558,  573,  583,  594,  607,  621,  635,  646,  659,  669,  676,  681,  690,  703,  711,
     720,  728,  738,  746,  751,  759,  768,  775,  783,  789,  797,  804,  810,  815,  821,  830,
     835,  842,  847,  852,  859,  862,  868,  874,  879,  886,  891,  897,  902,  911,  916,  921,
     926,  930,  936,  940,  944,  948,  952,  957,  962,  966,  970,  974,  978,  980,  984,  988,
     992,  996, 1000, 1004, 1008, 1011, 1014, 1018, 1022, 1025, 1029, 1032, 1035, 1038, 1040, 1041,
    1044, 1048, 1051, 1054, 1057, 1061, 1063, 1065, 1068, 1071, 1075, 1078, 1081, 1084, 1087, 1090,
    1091, 1094, 1096, 1099, 1102, 1105, 1107, 1108, 1111, 1114, 1117, 1120, 1122, 1124, 1127, 1130,
    1132, 1135, 1138, 1140, 1142, 1146, 1148, 1151, 1153, 1154, 1156, 1159, 1161, 1163, 1165, 1168,
    1170, 1172, 1173, 1176, 1178, 1180, 1182, 1185, 1187, 1189, 1190, 1193, 1195, 1197, 1199, 1202,
    1204, 1206, 1208, 1209, 1211, 1213, 1215, 1217, 1219, 1221, 1222, 1224, 1225, 1227, 1228, 1230,
    1232, 1234, 1236, 1237, 1238, 1240, 1242, 1243, 1245, 1247, 1249, 1251, 1252, 1253, 1255, 1256,
    1258, 1260, 1262, 1263, 1265, 1268, 1270, 1272, 1274, 1275, 1276, 1279, 1280, 1282, 1283, 1284,
    1286, 1287, 1289, 1290, 1292, 1293, 1294, 1296, 1297, 1299, 1300, 1302, 1303, 1304, 1305, 1307,
    1308, 1310, 1311, 1313, 1314, 1316, 1317, 1318, 1319, 1321, 1322, 1323, 1325, 1326, 1328, 1329,
    1330, 1332, 1334, 1335, 1337, 1338, 1339, 1341, 1342, 1343, 1345, 1346, 1347, 1348, 1349, 1351,
    1352, 1353, 1354, 1355, 1356, 1357, 1358, 1360, 1361, 1362, 1363, 1364, 1365, 1366, 1367, 1368,
    1369, 1370, 1371, 1373, 1374, 1375, 1376, 1377, 1378, 1379, 1380, 1381, 1382, 1383, 1384, 1385,
    1387, 1388, 1389, 1390, 1391, 1392, 1393, 1395, 1396, 1397, 1398, 1399, 1400, 1401, 1402, 1403,
    1404, 1405, 1406, 1407, 1408, 1409, 1410, 1411, 1412, 1413, 1414, 1415, 1416, 1417, 1418, 1419,
    1420, 1421, 1422, 1423, 1424, 1425, 1426, 1427, 1428, 1429, 1430, 1431, 1432, 1433, 1434, 1435,
    1436, 1437, 1438, 1439, 1440, 1441, 1442, 1443, 1444, 1445, 1446, 1447, 1448, 1449, 1450, 1451,
    1452, 1453, 1454, 1455, 1456, 1457, 1457, 1458, 1459, 1460, 1461, 1462, 1463, 1464, 1465, 1466,
    1467, 1467, 1468, 1469, 1470, 1471, 1471, 1472, 1473, 1473, 1474, 1475, 1476, 1477, 1478, 1479,
    1480, 1481, 1481, 1482, 1483, 1484, 1484, 1485, 1486, 1487, 1488, 1489, 1490, 1490, 1491, 1492,
    1493, 1494, 1495, 1496, 1497, 1498, 1499, 1500, 1501, 1502, 1503, 1504, 1505, 1506, 1507, 1508,
    1509, 1510, 1511, 1512, 1513, 1514, 1515, 1516, 1517, 1518, 1519, 1520, 1521, 1522, 1523, 1524,
    1524, 1524, 1524, 1524, 1524, 1524, 1524, 1525, 1526, 1527, 1528, 1529, 1530, 1531, 1532, 1533,
    1534, 1535, 1536, 1537, 1538, 1539, 1540, 1541, 1542, 1543, 1544, 1545, 1546, 1547, 1548, 1549,
    1550, 1551, 1552, 1552, 1552, 1552, 1552, 1552, 1552, 1552, 1552, 1552, 1552, 1552, 1552, 1553,
    1554, 1554, 1555, 1556, 1556, 1557, 1557, 1558, 1559, 1559, 1560, 1561, 1562, 1562, 1563, 1564,
    1564, 1565, 1565, 1566, 1566, 1567, 1567, 1567, 1568, 1569, 1569, 1570, 1571, 1572, 1572, 1573,
    1574, 1574, 1575, 1575, 1576, 1577, 1578, 1578, 1579, 1580, 1581, 1582, 1583, 1584, 1585, 1585,
    1586, 1586, 1587, 1587, 1588, 1588, 1588, 1588, 1589, 1589, 1589, 1589, 1590, 1590, 1590, 1590,
    1591, 1592, 1593, 1593, 1594, 1595, 1596, 1596, 1597, 1597, 1598, 1598, 1599, 1599, 1600, 1600,
    1601, 1602, 1603, 1603, 1604, 1604, 1605, 1605, 1606, 1606, 1607, 1607, 1608, 1608, 1609, 1609,
    1610, 1610, 1611, 1611, 1612, 1612, 1613, 1613, 1614, 1615, 1615, 1616, 1617, 1617, 1618, 1618,
    1619, 1619, 1620, 1620, 1621, 1621, 1622, 1622, 1623, 1624, 1625, 1626, 1627, 1627, 1628, 1628,
    1629, 1629, 1630, 1630, 1631, 1631, 1632, 1632, 1633, 1633, 1634, 1634, 1635, 1635, 1636, 1636,
    1637, 1638, 1638, 1639, 1640, 1640, 1641, 1641, 1642, 1642, 1643, 1643, 1644, 1644, 1645, 1645,
    1646, 1647, 1647, 1648, 1648, 1649, 1649, 1650, 1650, 1651, 1651, 1652, 1653, 1653, 1654, 1654,
    1655, 1656, 1656, 1657, 1657, 1658, 1658, 1659, 1659, 1660, 1660, 1661, 1662, 1662, 1663, 1663,
    1664, 1664, 1664, 1665, 1665, 1665, 1666, 1666, 1667, 1667, 1668, 1668, 1669, 1669, 1670, 1670,
    1671, 1671, 1672, 1672, 1673, 1673, 1674, 1674, 1675, 1675, 1676, 1676, 1676, 1677, 1677, 1678,
    1678, 1679, 1679, 1679, 1680, 1680, 1681, 1681, 1682, 1682, 1683, 1683, 1684, 1684, 1685, 1685,
    1686, 1686, 1686, 1686, 1687, 1687, 1687, 1688, 1688, 1689, 1689, 1690, 1690, 1691, 1692, 1693,
    1693, 1694, 1694, 1695, 1695, 1696, 1696, 1697, 1697, 1698, 1698, 1699, 1699, 1700, 1700, 1701,
    1701, 1701, 1702, 1702, 1702, 1703, 1703, 1704, 1704, 1705, 1705, 1706, 1706, 1707, 1707, 1708,
    1708, 1709, 1709, 1710, 1710, 1710, 1711, 1711, 1711, 1712, 1712, 1713, 1713, 1714, 1714, 1715,
    1715, 1716, 1716, 1717, 1717, 1718, 1718, 1719, 1719, 1720, 1720, 1721, 1721, 1722, 1722, 1723,
    1723, 1724, 1724, 1724, 1724, 1725, 1725, 1725, 1726, 1726, 1726, 1727, 1727, 1728, 1728, 1729,
    1729, 1730, 1730, 1730, 1731, 1731, 1732, 1732, 1732, 1733, 1733, 1733, 1734, 1734, 1734, 1735,
    1735, 1736, 1736, 1736, 1736, 1737, 1737, 1738, 1738, 1739, 1739, 1739, 1740, 1740, 1740, 1741,
    1741, 1741, 1742, 1742, 1743, 1743, 1743, 1744, 1744, 1744, 1745, 1745, 1746, 1747, 1747, 1748,
    1748, 1749, 1749, 1749, 1750, 1750, 1751, 1751, 1751, 1752, 1752, 1752, 1752, 1753, 1753, 1754,
    1754, 1755, 1755, 1756, 1756, 1756, 1757, 1757, 1757, 1758, 1758, 1759, 1759, 1760, 1760, 1761,
    1761, 1761, 1762, 1762, 1762, 1763, 1763, 1763, 1764, 1764, 1765, 1765, 1765, 1766, 1766, 1766,
    1766, 1767, 1767, 1767, 1767, 1768, 1768, 1769, 1769, 1770, 1770, 1770, 1771, 1771, 1771, 1772,
    1772, 1772, 1773, 1773, 1773, 1774, 1774, 1775, 1775, 1776, 1776, 1776, 1776, 1777, 1777, 1777,
    1778, 1778, 1778, 1779, 1779, 1779, 1780, 1780, 1781, 1781, 1782, 1782, 1782, 1783, 1783, 1784,
    1784, 1784, 1785, 1785, 1786, 1786, 1787, 1787, 1788, 1788, 1789, 1789, 1789, 1789, 1790, 1790,
    1791, 1791, 1792, 1792, 1792, 1792, 1793, 1793, 1793, 1793, 1794, 1794, 1794, 1794, 1795, 1795,
    1796, 1796, 1796, 1797, 1797, 1798, 1798, 1799, 1799, 1799, 1800, 1800, 1800, 1800, 1801, 1801,
    1801, 1801, 1802, 1802, 1802, 1803, 1803, 1804, 1804, 1804, 1805, 1805, 1805, 1805, 1806, 1806,
    1806, 1806, 1807, 1807, 1807, 1807, 1808, 1808, 1809, 1809, 1810, 1810, 1810, 1810, 1811, 1811,
    1811, 1811, 1812, 1812, 1813, 1813, 1814, 1814, 1814, 1814, 1815, 1815, 1815, 1815, 1815, 1815,
    1816, 1816, 1816, 1816, 1816, 1816, 1816, 1816, 1816, 1816, 1817, 1817, 1817, 1817, 1818, 1818,
    1818, 1818, 1819, 1819, 1819, 1819, 1820, 1820, 1820, 1820, 1821, 1821, 1822, 1822, 1822, 1823,
    1823, 1823, 1824, 1824, 1824, 1824, 1825, 1825, 1825, 1825, 1826, 1826, 1826, 1826, 1827, 1827,
    1828, 1828, 1829, 1829, 1829, 1829, 1830, 1830, 1830, 1831, 1831, 1832, 1832, 1832, 1833, 1833,
    1833, 1833, 1834, 1834, 1834, 1835, 1835, 1835, 1836, 1836, 1837, 1837, 1837, 1837, 1838, 1838,
    1838, 1838, 1839, 1839, 1840, 1840, 1841, 1841, 1841, 1841, 1842, 1842, 1842, 1842, 1843, 1843,
    1843, 1843, 1844, 1844, 1845, 1845, 1846, 1846, 1846, 1846, 1847, 1847, 1847, 1848, 1848, 1849,
    1849, 1849, 1850, 1850, 1850, 1850, 1850, 1851, 1851, 1851, 1851, 1852, 1852, 1852, 1853, 1853,
    1854, 1854, 1854, 1855, 1855, 1855, 1855, 1856, 1856, 1856, 1856, 1857, 1857, 1857, 1857, 1858,
    1858, 1858, 1858, 1859, 1859, 1859, 1859, 1860, 1860, 1861, 1861, 1862, 1862, 1862, 1862, 1863,
    1863, 1863, 1863, 1864, 1864, 1864, 1864, 1865, 1865, 1865, 1865, 1866, 1866, 1866, 1866, 1867,
    1867, 1867, 1867, 1868, 1868, 1868, 1868, 1869, 1869, 1869, 1869, 1870, 1870, 1870, 1870, 1871,
    1871, 1871, 1871, 1872, 1872, 1873, 1873, 1874, 1874, 1874, 1874, 1875, 1875, 1875, 1875, 1876,
    1876, 1876, 1876, 1877, 1877, 1877, 1877, 1878, 1878, 1878, 1878, 1879, 1879, 1880, 1880, 1881,
    1881, 1881, 1881, 1882, 1882, 1882, 1882, 1883, 1883, 1883, 1883, 1884, 1884, 1884, 1884, 1885,
    1885, 1885, 1885, 1886, 1886, 1886, 1886, 1887, 1887, 1887, 1887, 1888, 1888, 1888, 1888, 1889,
    1889, 1889, 1889, 1890, 1890, 1890, 1890, 1891, 1891, 1891, 1891, 1892, 1892, 1892, 1893, 1893,
    1893, 1894, 1894, 1895, 1895, 1895, 1895, 1896, 1896, 1896, 1896, 1897, 1897, 1897, 1897, 1898,
    1898, 1898, 1898, 1899, 1899, 1899, 1899, 1900, 1900, 1900, 1900, 1901, 1901, 1901, 1901, 1902,
    1902, 1902, 1902, 1903, 1903, 1903, 1904, 1904, 1904, 1905, 1905, 1906, 1906, 1906, 1906, 1907,
    1907, 1907, 1907, 1908, 1908, 1908, 1908, 1909, 1909, 1909, 1909, 1910, 1910, 1910, 1910, 1911,
    1911, 1911, 1912, 1912, 1913, 1913, 1913, 1914, 1914, 1914, 1914, 1914, 1915, 1915, 1915, 1915,
    1916, 1916, 1916, 1916, 1917, 1917, 1917, 1917, 1918, 1918, 1918, 1918, 1919, 1919, 1919, 1919,
    1920, 1920, 1920, 1920, 1921, 1921, 1921, 1921, 1922, 1922, 1922, 1922, 1923, 1923, 1923, 1923,
    1924, 1924, 1924, 1924, 1925, 1925, 1925, 1925, 1925, 1925, 1925, 1925, 1926, 1926, 1926, 1926,
    1927, 1927, 1927, 1927, 1928, 1928, 1928, 1928, 1929, 1929, 1929, 1929, 1930, 1930, 1930, 1930,
    1931, 1931, 1931, 1931, 1932, 1932, 1932, 1932, 1933, 1933, 1933, 1933, 1934, 1934, 1934, 1934,
    1935, 1935, 1935, 1935, 1935, 1935, 1935, 1935, 1936, 1936, 1936, 1936, 1937, 1937, 1937, 1937,
    1938, 1938, 1938, 1939, 1939, 1939, 1939, 1939, 1940, 1940, 1940, 1940, 1941, 1941, 1941, 1941,
    1942, 1942, 1942, 1942, 1943, 1943, 1943, 1943, 1944, 1944, 1944, 1944, 1945, 1945, 1945, 1945,
    1946, 1946, 1946, 1946, 1947, 1947, 1947, 1947, 1948, 1948, 1948, 1948, 1949, 1949, 1949, 1949,
    1950, 1950, 1950, 1950, 1950, 1950, 1950, 1950, 1951, 1951, 1951, 1951, 1952, 1952, 1952, 1952,
    1952, 1952, 1952, 1952, 1953, 1953, 1953, 1953, 1954, 1954, 1954, 1954, 1955, 1955, 1955, 1955,
    1956, 1956, 1956, 1956, 1957, 1957, 1957, 1957, 1958, 1958, 1958, 1958, 1959, 1959, 1959, 1959,
    1960, 1960, 1960, 1960, 1961, 1961, 1961, 1961, 1962, 1962, 1962, 1962, 1962, 1962, 1962, 1962,
    1963, 1963, 1963, 1963, 1964, 1964, 1964, 1964, 1965, 1965, 1965, 1965, 1965, 1966, 1966, 1966,
    1966, 1967, 1967, 1967, 1967, 1968, 1968, 1968, 1968, 1969, 1969, 1969, 1969, 1970, 1970, 1970,
    1970, 1971, 1971, 1971, 1971, 1972, 1972, 1972, 1972, 1973, 1973, 1973, 1973, 1974, 1974, 1974,
    1974, 1975, 1975, 1975, 1975, 1976, 1976, 1976, 1976, 1977, 1977, 1977, 1977, 1978, 1978, 1978,
    1978, 1979, 1979, 1979, 1979, 1980, 1980, 1980, 1980, 1981, 1981, 1981, 1981, 1982, 1982, 1982,
    1982, 1983, 1983, 1983, 1983, 1983, 1983, 1983, 1983, 1984, 1984, 1984, 1984, 1985, 1985, 1985,
    1985, 1986, 1986, 1986, 1986, 1986, 1986, 1986, 1986, 1987, 1987, 1987, 1987, 1988, 1988, 1988,
    1988, 1989, 1989, 1989, 1989, 1989, 1989, 1989, 1989, 1990, 1990, 1990, 1990, 1991, 1991, 1991,
    1991, 1992, 1992, 1992, 1992, 1993, 1993, 1993, 1993, 1993, 1993, 1993, 1993, 1993, 1993, 1993,
    1993, 1995, 1995, 1995, 1995, 1996, 1996, 1996, 1996, 1996, 1996, 1996, 1996, 1997, 1997, 1997,
    1997, 1998, 1998, 1998, 1998, 1999, 1999, 1999, 1999, 1999, 1999, 1999, 1999, 2000, 2000, 2000,
    2000, 2001, 2001, 2001, 2001, 2002, 2002, 2002, 2002, 2002, 2002, 2002, 2002, 2003, 2003, 2003,
    2003, 2004, 2004, 2004, 2004, 2004, 2004, 2004, 2004, 2005, 2005, 2005, 2005, 2006, 2006, 2006,
    2006, 2006, 2007, 2007, 2007, 2008, 2008, 2008, 2008, 2008, 2008, 2008, 2008, 2009, 2009, 2009,
    2009, 2010, 2010, 2010, 2010, 2011, 2011, 2011, 2011, 2011, 2011, 2011, 2011, 2011, 2012, 2012,
    2012, 2012, 2013, 2013, 2013, 2013, 2014, 2014, 2014, 2014, 2015, 2015, 2015, 2015, 2015, 2015,
    2015, 2015, 2016, 2016, 2016, 2016, 2017, 2017, 2017, 2017, 2018, 2018, 2018, 2018, 2019, 2019,
    2019, 2019, 2019, 2019, 2019, 2019, 2020, 2020, 2020, 2020, 2021, 2021, 2021, 2021, 2021, 2021,
    2021, 2021, 2022, 2022, 2022, 2022, 2023, 2023, 2023, 2023, 2024, 2024, 2024, 2024, 2025, 2025,
    2025, 2025, 2026, 2026, 2026, 2026, 2027, 2027, 2027, 2027, 2027, 2027, 2027, 2027, 2028, 2028,
    2028, 2028, 2029, 2029, 2029, 2029, 2029, 2029, 2029, 2029, 2030, 2030, 2030, 2030, 2031, 2031,
    2031, 2031, 2032, 2032, 2032, 2032, 2032, 2032, 2033, 2033, 2033, 2033, 2033, 2033, 2034, 2034,
    2034, 2034, 2035, 2035, 2035, 2035, 2036, 2036, 2036, 2036, 2037, 2037, 2037, 2037, 2037, 2037,
    2037, 2037, 2038, 2038, 2038, 2038, 2039, 2039, 2039, 2039, 2039, 2040, 2040, 2040, 2040, 2040,
    2040, 2041, 2041, 2041, 2041, 2041, 2042, 2042, 2042, 2042, 2042, 2042, 2042, 2043, 2043, 2043,
    2043, 2044, 2044, 2044, 2044, 2045, 2045, 2045, 2045, 2045, 2046, 2046, 2046, 2047, 2047, 2047,
};

struct Chip {
    QcomGeniI2cBus bus;
    DaguMmioWindow se;
    BOOL prepared;
    UINT32 config;     /* proto << 24 | M_CLK_CFG, for the init line */
    UINT32 ifDis;      /* SE_GENI_IF_DISABLE (0x64) */
    UINT32 sclRaw;     /* SE_I2C_SCL_COUNTERS (0x278) before the bus's 400 kHz fallback */
    UINT32 status;     /* SE_GENI_STATUS (0x40) */
    UINT32 dmaMode;    /* SE_GENI_DMA_MODE_EN (0x258) */
    UINT32 gsiEn;      /* SE_GSI_EVENT_EN (0xe18) */
    UINT32 ios;        /* SE_GENI_IOS (0x908) */
};

Chip gChip[2];
BOOL gReady;
UINT32 gLevel;
UINT32 gErrors;

/* The engine as the shared GENI core wants it: one injected read and one injected write over the
 * window this file owns. DaguMmio does the barrier and the bounds check, so there is no volatile
 * pointer arithmetic left in this file. */
UINT32 ioRead(VOID *ctx, UINT32 reg)
{
    return daguMmioRd32(static_cast<const DaguMmioWindow *>(ctx), reg);
}

VOID ioWrite(VOID *ctx, UINT32 reg, UINT32 value)
{
    daguMmioWr32(static_cast<const DaguMmioWindow *>(ctx), reg, value);
}

/* QcomGeniI2cBus's poll delay: the bus owns the loop (and the cancel/abort recovery), this file
 * owns the clock the loop waits on. */
VOID delayUs(UINT32 us) { IODelay(us); }

/* Votes the two engines' branches on again -- they may have been gated off by whatever owned them
 * before -- and leaves every other bit of the register alone: qcomGccVoteSet() is set-only, so
 * this call cannot stop a neighbour's serial engine. The readback is part of the sequence, not a
 * diagnostic (a vote register that is clock-gated reads back 0), so a shortfall is reported. */
bool voteClocks(void)
{
    UINT32 readback = 0u;
    if (qcomGccVoteSet(kGccVote, kWrap1BacklightVote, &readback) == FALSE) {
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "wrap1 vote short: wanted 0x%x read 0x%x\n",
                  (unsigned)kWrap1BacklightVote, (unsigned)readback);
        return false;
    }
    return true;
}

/* The shared HWEN pin: function 0 (GPIO), no pull, 6 mA, output enable, driven high. The vendor's
 * ktz8866,hwen-gpio = <&tlmm 139 0x00> is active high, so the boost comes up while the pin stays
 * driven.
 *
 * R2 of this file: the panel's backlight enable is NEVER dropped from here. This is the only place
 * that touches the pad, it runs on the init path, and both operations only ever drive it high --
 * the output latch is preloaded while the pad is still an input, so enabling the driver cannot
 * glitch a low pulse into the boost. */
bool hwenRaise(void)
{
    if (qcomTlmmSetOut(kHwenTile, kHwenGpio, TRUE) == FALSE) return false;
    return qcomTlmmConfig(kHwenTile, kHwenGpio, 0u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_6MA,
                          TRUE) != FALSE;
}

/* Maps one engine, records the GENI state the boot loader left behind (reads only: nothing that
 * was already right is reprogrammed), then hands the engine to QcomGeniI2cBus, which applies the
 * QUP bring-up defaults and -- only when the clock or the SCL timing reads back as unset -- the
 * SM8250 400 kHz fallback. chip.config receives proto << 24 | M_CLK_CFG either way. */
bool prepareChip(Chip &chip, UINT64 base)
{
    if (daguMmioMapOnce(&chip.se, base, (UINT32)kChipSize, DAGU_MMIO_CACHE_INHIBIT) == FALSE) {
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "engine 0x%llx map failed\n", (unsigned long long)base);
        return false;
    }
    chip.ifDis   = daguMmioRd32(&chip.se, SE_GENI_IF_DISABLE);
    chip.sclRaw  = daguMmioRd32(&chip.se, SE_I2C_SCL_COUNTERS);
    chip.status  = daguMmioRd32(&chip.se, SE_GENI_STATUS);
    chip.dmaMode = daguMmioRd32(&chip.se, SE_GENI_DMA_MODE_EN);
    chip.gsiEn   = daguMmioRd32(&chip.se, SE_GSI_EVENT_EN);
    chip.ios     = daguMmioRd32(&chip.se, 0x908u);

    const QcomGeniIo io = {&chip.se, ioRead, ioWrite};
    QcomGeniI2cBusConfig config = QCOM_I2C_BUS_CONFIG_INIT;
    config.address = kAddress;
    config.timeoutUs = kStepTimeoutUs;
    config.udelay = delayUs;
    const INT32 rc = qcom_i2c_bus_init(&chip.bus, &io, &config);
    chip.config = chip.bus.protoClock;
    chip.prepared = rc == QCOM_I2C_OK;
    if (!chip.prepared) {
        LOG_ERROR(TAG_DISPLAY, DISP_BL,
                  "engine 0x%llx not usable rc=%d cfg=0x%x if_dis=0x%x scl=0x%x\n",
                  (unsigned long long)base, (INT32)rc, (unsigned)chip.config,
                  (unsigned)chip.ifDis, (unsigned)chip.sclRaw);
    }
    return chip.prepared;
}

bool writeReg(Chip &chip, UINT8 reg, UINT8 value)
{
    if (!chip.prepared) return false;
    if (qcom_i2c_write_reg8(&chip.bus, kAddress, reg, value) != QCOM_I2C_OK) {
        gErrors = gErrors + 1;
        return false;
    }
    return true;
}

bool readReg(Chip &chip, UINT8 reg, UINT8 *value)
{
    if (!chip.prepared) return false;
    if (qcom_i2c_read_reg8(&chip.bus, kAddress, reg, value) != QCOM_I2C_OK) {
        gErrors = gErrors + 1;
        return false;
    }
    return true;
}

}  // namespace

BOOL dagu_bl_init(void)
{
    if (gReady) return true;

    /* QcomClk maps the one GCC window the whole kext shares; without it nothing below can be
     * clocked, which is the same "both chips stay dark" outcome the local map used to report. */
    if (qcomGccWindow() == nullptr) {
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "gcc window map failed; both chips stay dark\n");
        return false;
    }
    if (!voteClocks()) {
        /* A short vote is not fatal here: the boot loader may still have left the engines clocked,
         * and prepareChip()'s bounded reads decide that. It is logged because a 0x52008 that reads
         * back without these bits is the usual reason a serial engine looks dead. */
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "wrap1 vote short; the engines may stay gated\n");
    }

    if (!hwenRaise()) {
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "hwen gpio %u map failed; boost stays off\n", kHwenGpio);
    }

    const bool a = prepareChip(gChip[0], kChipBase[0]);
    const bool b = prepareChip(gChip[1], kChipBase[1]);
    /* Both chips wake from HWEN at the same time; the first access waits for the
     * boost to be in regulation. */
    IODelay(kPowerUpUs);

    UINT8 lsb[2] = {0xff, 0xff}, msb[2] = {0xff, 0xff}, enable[2] = {0xff, 0xff},
          flags[2] = {0xff, 0xff};
    if (a) {
        (void)readReg(gChip[0], kRegBrtLsb, &lsb[0]);
        (void)readReg(gChip[0], kRegBrtMsb, &msb[0]);
        (void)readReg(gChip[0], kRegBlEnable, &enable[0]);
        (void)readReg(gChip[0], kRegFlags, &flags[0]);
    }
    if (b) {
        (void)readReg(gChip[1], kRegBrtLsb, &lsb[1]);
        (void)readReg(gChip[1], kRegBrtMsb, &msb[1]);
        (void)readReg(gChip[1], kRegBlEnable, &enable[1]);
        (void)readReg(gChip[1], kRegFlags, &flags[1]);
    }

    LOG_INFO(TAG_DISPLAY, DISP_BL, "dual KTZ8866 ready: A=%d B=%d level=%u errors=%u\n",
             a ? 1 : 0, b ? 1 : 0, gLevel, gErrors);
    if (!a || !b) {
        LOG_WARN(TAG_DISPLAY, DISP_BL, "one KTZ8866 did not come up (A=%d B=%d); the other string drives the panel\n",
                 a ? 1 : 0, b ? 1 : 0);
    }
    LOG_DEBUG(TAG_DISPLAY, DISP_BL, "init A=%d B=%d cfgA=0x%x cfgB=0x%x "
              "A[lsb=0x%x msb=0x%x en=0x%x flags=0x%x] "
              "B[lsb=0x%x msb=0x%x en=0x%x flags=0x%x]\n",
              a ? 1 : 0, b ? 1 : 0, gChip[0].config, gChip[1].config,
              lsb[0], msb[0], enable[0], flags[0],
              lsb[1], msb[1], enable[1], flags[1]);
    LOG_DEBUG(TAG_DISPLAY, DISP_BL, "se A[ifDis=0x%x scl=0x%x st=0x%x dma=0x%x gsi=0x%x ios=0x%x err=%u/0x%x] "
              "B[ifDis=0x%x scl=0x%x st=0x%x dma=0x%x gsi=0x%x ios=0x%x err=%u/0x%x]\n",
              gChip[0].ifDis, gChip[0].sclRaw, gChip[0].status, gChip[0].dmaMode,
              gChip[0].gsiEn, gChip[0].ios, (unsigned)gChip[0].bus.eng.error,
              (unsigned)gChip[0].bus.eng.errorStatus,
              gChip[1].ifDis, gChip[1].sclRaw, gChip[1].status, gChip[1].dmaMode,
              gChip[1].gsiEn, gChip[1].ios, (unsigned)gChip[1].bus.eng.error,
              (unsigned)gChip[1].bus.eng.errorStatus);

    gReady = a || b;
    return gReady;
}

bool dagu_bl_set_brightness(UINT32 level_0_to_2047)
{
    if (level_0_to_2047 > kMaxLevel) level_0_to_2047 = kMaxLevel;
    if (!gReady && !dagu_bl_init()) return false;

    const UINT16 code = kBlRemap[level_0_to_2047];
    const UINT8 enable = level_0_to_2047 ? kBlEnableOn : kBlEnableOff;
    bool wrote = false, failed = false;

    for (UINTN i = 0; i < 2; ++i) {
        Chip &chip = gChip[i];
        if (!chip.prepared) continue;   /* init found it dead; the other still lights the panel */
        /* Enable first: the level registers are only transferred to the current
         * sinks while BL_EN is set; off writes 0x0f and leaves them dark. */
        const bool thisOk = writeReg(chip, kRegBlEnable, enable) &&
                            writeReg(chip, kRegBrtLsb, (UINT8)(code & 7u)) &&
                            writeReg(chip, kRegBrtMsb, (UINT8)((code >> 3) & 0xffu));
        wrote = true;
        if (!thisOk) {
            failed = true;
            LOG_ERROR(TAG_DISPLAY, DISP_BL, "chip %c write failed level=%u errors=%u err=%u/0x%x\n",
                      i ? 'B' : 'A', level_0_to_2047, gErrors,
                      (unsigned)chip.bus.eng.error, (unsigned)chip.bus.eng.errorStatus);
        }
    }

    if (!failed) gLevel = level_0_to_2047;
    return wrote && !failed;
}

UINT32 dagu_bl_get_brightness(void)
{
    return gLevel;
}
