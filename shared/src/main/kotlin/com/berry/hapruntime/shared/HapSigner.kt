package com.berry.hapruntime.shared

import com.berry.hapruntime.shared.Der.bits
import com.berry.hapruntime.shared.Der.int
import com.berry.hapruntime.shared.Der.octets
import com.berry.hapruntime.shared.Der.oid
import com.berry.hapruntime.shared.Der.seq
import com.berry.hapruntime.shared.Der.time
import com.berry.hapruntime.shared.Der.tlv
import com.berry.hapruntime.shared.Der.utf8
import java.io.ByteArrayOutputStream
import java.io.EOFException
import java.io.File
import java.io.IOException
import java.io.OutputStream
import java.io.RandomAccessFile
import java.math.BigInteger
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.KeyFactory
import java.security.KeyPairGenerator
import java.security.MessageDigest
import java.security.PrivateKey
import java.security.PublicKey
import java.security.SecureRandom
import java.security.Signature
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.security.spec.ECGenParameterSpec
import java.security.spec.PKCS8EncodedKeySpec
import java.util.Base64
import java.util.Date
import java.util.UUID

/**
 * 鸿蒙 HAP v3 机端签名器（含 4 KB fs-verity 代码签名 Merkle 树与 PKCS#7 Profile）。
 * 遵循 OpenHarmony hap-sign-tool 格式规范；每台手机首次使用时本地生成独立 P-256 CA 与叶证书，
 * 根私钥签发叶证书后立即丢弃，绝不硬编码进仓库。
 */
object HapSigner {
    private const val SUBJECT_PREFIX = "C=ZZ, O=Berry, OU=BerryHapRuntime, CN="
    private const val ROOT_CN = "Berry HAP Local Root"
    private const val LEAF_CN = "Berry HAP Local Application"
    private const val TRUST_SOURCE = "berry-hap-runtime-local"

    private val MAGIC_V3 = "<hap sign block>".toByteArray(Charsets.US_ASCII)
    private val MAGIC_V2 = "HAP Sig Block 42".toByteArray(Charsets.US_ASCII)

    private val OID_ECDSA_SHA256 = seq(oid("1.2.840.10045.4.3.2"))
    private val OID_SHA256 = seq(oid("2.16.840.1.101.3.4.2.1"), tlv(0x05))
    private val OID_PKCS7_DATA = oid("1.2.840.113549.1.7.1")

    class SigningKeys(
        val rootCertDer: ByteArray,
        val leafCertDer: ByteArray,
        val leafPrivateKey: PrivateKey,
        val leafSerial: BigInteger,
    )

    private fun dnSeq(cn: String): ByteArray = seq(
        tlv(0x31, seq(oid("2.5.4.6"), tlv(0x13, "ZZ".toByteArray(Charsets.US_ASCII)))),
        tlv(0x31, seq(oid("2.5.4.10"), utf8("Berry"))),
        tlv(0x31, seq(oid("2.5.4.11"), utf8("BerryHapRuntime"))),
        tlv(0x31, seq(oid("2.5.4.3"), utf8(cn))),
    )

    private fun ecdsaSign(key: PrivateKey, data: ByteArray): ByteArray =
        Signature.getInstance("SHA256withECDSA").run {
            initSign(key)
            update(data)
            sign()
        }

    private fun sha256(vararg chunks: ByteArray): ByteArray =
        MessageDigest.getInstance("SHA-256").run {
            chunks.forEach { update(it) }
            digest()
        }

    private fun toPem(der: ByteArray): String =
        "-----BEGIN CERTIFICATE-----\n" +
            Base64.getMimeEncoder(64, "\n".toByteArray(Charsets.US_ASCII)).encodeToString(der) +
            "\n-----END CERTIFICATE-----\n"

    /** 加载或原子创建每设备独立的本地签名密钥对（根私钥签发后即销毁，不落盘）。 */
    @Synchronized
    fun loadOrCreateKeys(dir: File): SigningKeys {
        if (!dir.exists()) {
            val tmp = File(dir.path + ".tmp")
            tmp.deleteRecursively()
            if (!tmp.mkdirs()) throw IOException("无法创建密钥目录: $tmp")
            fun genPair() = KeyPairGenerator.getInstance("EC").run {
                initialize(ECGenParameterSpec("secp256r1"))
                generateKeyPair()
            }
            val rootPair = genPair()
            val leafPair = genPair()
            val from = Date(System.currentTimeMillis() - 86_400_000L * 3650)
            val to = Date(System.currentTimeMillis() + 86_400_000L * 7300)
            val derTrue = tlv(0x01, byteArrayOf(-1))

            fun buildCert(cn: String, pub: PublicKey, isCa: Boolean): ByteArray {
                val ext = if (isCa) {
                    seq(
                        seq(oid("2.5.29.19"), derTrue, octets(seq(derTrue))),
                        seq(oid("2.5.29.15"), derTrue, octets(bits(byteArrayOf(6), 1))),
                    )
                } else {
                    seq(seq(oid("2.5.29.15"), derTrue, octets(bits(byteArrayOf(-128), 7))))
                }
                val serial = BigInteger(119, SecureRandom()).setBit(118)
                val tbs = seq(
                    tlv(0xa0, int(2)),
                    int(serial),
                    OID_ECDSA_SHA256,
                    dnSeq(ROOT_CN),
                    seq(time(from), time(to)),
                    dnSeq(cn),
                    pub.encoded,
                    tlv(0xa3, ext),
                )
                return seq(tbs, OID_ECDSA_SHA256, bits(ecdsaSign(rootPair.private, tbs)))
            }

            File(tmp, "root.der").writeBytes(buildCert(ROOT_CN, rootPair.public, isCa = true))
            File(tmp, "app.der").writeBytes(buildCert(LEAF_CN, leafPair.public, isCa = false))
            File(tmp, "app.key").writeBytes(leafPair.private.encoded)
            if (!tmp.renameTo(dir)) throw IOException("无法原子落盘签名目录: $dir")
        }

        val rootDer = File(dir, "root.der").readBytes()
        val leafDer = File(dir, "app.der").readBytes()
        val key = KeyFactory.getInstance("EC").generatePrivate(PKCS8EncodedKeySpec(File(dir, "app.key").readBytes()))
        val cert = CertificateFactory.getInstance("X.509").generateCertificate(leafDer.inputStream()) as X509Certificate
        return SigningKeys(rootDer, leafDer, key, cert.serialNumber)
    }

    /** 将本机公钥 CA 幂等注入运行时 `/system/etc/security/` 信任表（保留原有条目）。 */
    fun ensureTrusted(securityDir: File, keys: SigningKeys): Boolean {
        val caFile = File(securityDir, "trusted_root_ca.json")
        val srcFile = File(securityDir, "trusted_apps_sources.json")
        if (!caFile.isFile || !srcFile.isFile) return false

        @Suppress("UNCHECKED_CAST")
        val roots = LinkedHashMap(MiniJson.parse(caFile.readText()) as Map<String, Any?>)
        @Suppress("UNCHECKED_CAST")
        val sources = LinkedHashMap(MiniJson.parse(srcFile.readText()) as Map<String, Any?>)

        val rootDn = SUBJECT_PREFIX + ROOT_CN
        val leafDn = SUBJECT_PREFIX + LEAF_CN
        val rootPem = toPem(keys.rootCertDer)
        val entry = linkedMapOf<String, Any?>(
            "name" to TRUST_SOURCE,
            "app-signing-cert" to leafDn,
            "profile-signing-certificate" to leafDn,
            "profile-debug-signing-certificate" to leafDn,
            "issuer-ca" to rootDn,
            "root-ca" to rootDn,
            "max-certs-path" to JsonNum("2"),
            "critialcal-cert-extension" to listOf("keyusage"),
        )
        val list = (sources["trust-app-source"] as? List<*>).orEmpty()
        val existing = list.firstOrNull { (it as? Map<*, *>)?.get("name") == TRUST_SOURCE }
        if (roots[rootDn] == rootPem && existing == entry) return false

        roots[rootDn] = rootPem
        sources["trust-app-source"] = list.filter { it !== existing } + entry
        atomicWriteText(caFile, MiniJson.stringify(roots))
        atomicWriteText(srcFile, MiniJson.stringify(sources))
        return true
    }

    private fun atomicWriteText(target: File, content: String) {
        val tmp = File(target.path + ".tmp")
        tmp.writeText(content)
        tmp.setReadable(true, false)
        if (!tmp.renameTo(target)) throw IOException("原子写入失败: $target")
    }

    /** 检测 .hap 是否已包含 HAP v2/v3 签名块。 */
    fun isSigned(file: File): Boolean = ZipReader(file).use { isSigned(it) }

    internal fun isSigned(zip: ZipReader): Boolean {
        if (zip.centralDirOffset < 32) return false
        val magic = zip.readBytes(zip.centralDirOffset - 20, 16)
        return magic.contentEquals(MAGIC_V3) || magic.contentEquals(MAGIC_V2)
    }

    private fun appIdentifier(keys: SigningKeys, bundleName: String): String =
        BigInteger(1, sha256(keys.leafCertDer, bundleName.toByteArray(Charsets.UTF_8))).toString().take(18)

    private fun buildProfileJson(keys: SigningKeys, bundleName: String, permissions: List<String>): ByteArray {
        val obj = linkedMapOf<String, Any?>(
            "version-name" to "2.0.0",
            "version-code" to JsonNum("2"),
            "app-distribution-type" to "os_integration",
            "uuid" to UUID.nameUUIDFromBytes(bundleName.toByteArray(Charsets.UTF_8)).toString(),
            "validity" to linkedMapOf(
                "not-before" to JsonNum("1577836800"),
                "not-after" to JsonNum("2524608000"),
            ),
            "type" to "release",
            "bundle-info" to linkedMapOf(
                "developer-id" to "BerryHapRuntime",
                "distribution-certificate" to toPem(keys.leafCertDer),
                "bundle-name" to bundleName,
                "apl" to "normal",
                "app-feature" to "hos_normal_app",
                "app-identifier" to appIdentifier(keys, bundleName),
            ),
            "acls" to linkedMapOf("allowed-acls" to permissions),
            "permissions" to linkedMapOf("restricted-permissions" to emptyList<String>()),
            "issuer" to TRUST_SOURCE,
        )
        return MiniJson.stringify(obj).toByteArray(Charsets.UTF_8)
    }

    private fun pkcs7Sign(keys: SigningKeys, content: ByteArray, ownerAppId: String? = null): ByteArray {
        fun attr(oidStr: String, v: ByteArray) = seq(oid(oidStr), tlv(0x31, v))
        val attrs = (
            listOf(
                attr("1.2.840.113549.1.9.3", OID_PKCS7_DATA),
                attr("1.2.840.113549.1.9.5", time(Date())),
                attr("1.2.840.113549.1.9.4", octets(sha256(content))),
            ) + listOfNotNull(ownerAppId?.let { attr("1.3.6.1.4.1.2011.2.376.1.4.1", utf8(it)) })
            ).sortedWith { a, b ->
            val n = minOf(a.size, b.size)
            (0 until n).firstOrNull { a[it] != b[it] }
                ?.let { (a[it].toInt() and 0xff) - (b[it].toInt() and 0xff) }
                ?: (a.size - b.size)
        }.toTypedArray()

        val signerInfo = seq(
            int(1),
            seq(dnSeq(ROOT_CN), int(keys.leafSerial)),
            OID_SHA256,
            tlv(0xa0, *attrs),
            OID_ECDSA_SHA256,
            octets(ecdsaSign(keys.leafPrivateKey, tlv(0x31, *attrs))),
        )
        val contentInfo = if (ownerAppId == null) {
            seq(OID_PKCS7_DATA, tlv(0xa0, octets(content)))
        } else {
            seq(OID_PKCS7_DATA)
        }
        return seq(
            oid("1.2.840.113549.1.7.2"),
            tlv(
                0xa0,
                seq(
                    int(1),
                    tlv(0x31, OID_SHA256),
                    contentInfo,
                    tlv(0xa0, keys.leafCertDer),
                    tlv(0x31, signerInfo),
                ),
            ),
        )
    }

    /** 4 KB 页级 SHA-256 fs-verity Merkle 树构造器。 */
    internal class FsVerityTree : OutputStream() {
        private val page = ByteArray(4096)
        private var pos = 0
        private val md = MessageDigest.getInstance("SHA-256")
        private val leafHashes = ByteArrayOutputStream()
        var totalSize = 0L
            private set

        override fun write(b: Int) = write(byteArrayOf(b.toByte()), 0, 1)

        override fun write(b: ByteArray, off: Int, len: Int) {
            var p = off
            val end = off + len
            totalSize += len
            while (p < end) {
                val k = minOf(4096 - pos, end - p)
                System.arraycopy(b, p, page, pos, k)
                pos += k
                p += k
                if (pos == 4096) flushPage()
            }
        }

        private fun flushPage() {
            page.fill(0, pos, 4096)
            leafHashes.write(md.digest(page))
            pos = 0
        }

        fun finish(): Pair<ByteArray, ByteArray> {
            if (pos > 0) flushPage()
            if (totalSize == 0L) return ByteArray(0) to ByteArray(0)
            if (totalSize <= 4096L) return ByteArray(0) to leafHashes.toByteArray()
            fun padTo4k(arr: ByteArray) = arr.copyOf(((arr.size + 4095) / 4096) * 4096)
            val levels = arrayListOf(padTo4k(leafHashes.toByteArray()))
            while (levels.last().size > 4096) {
                val prev = levels.last()
                val next = ByteArrayOutputStream()
                for (i in prev.indices step 4096) {
                    md.update(prev, i, 4096)
                    next.write(md.digest())
                }
                levels += padTo4k(next.toByteArray())
            }
            val treeBytes = ByteArrayOutputStream()
            levels.asReversed().forEach { treeBytes.write(it) }
            return treeBytes.toByteArray() to md.digest(levels.last())
        }
    }

    private fun pack(size: Int, fill: ByteBuffer.() -> Unit): ByteArray =
        ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN).apply(fill).array()

    private fun le32(vararg values: Int): ByteArray = pack(values.size * 4) { values.forEach { putInt(it) } }

    private fun buildFileSigEntry(
        keys: SigningKeys,
        ownerId: String,
        dataSize: Long,
        tree: ByteArray,
        rootHash: ByteArray,
        treeOffsetInHap: Long,
    ): ByteArray {
        val hasTree = if (treeOffsetInHap > 0L) 1 else 0
        val descriptor = pack(256) {
            put(1) // version
            put(1) // sha256
            put(12) // log2(4096)
            put(0)
            putInt(0)
            putLong(dataSize)
            put(rootHash.copyOf(64))
            position(112)
            putInt(hasTree)
            putInt(0)
            putLong(treeOffsetInHap)
        }
        val descHash = sha256(descriptor)
        val sig = pkcs7Sign(
            keys,
            pack(44) {
                put("FSVerity".toByteArray(Charsets.US_ASCII))
                putShort(1)
                putShort(32)
                put(descHash)
            },
            ownerAppId = ownerId,
        )
        val pad = (4 - sig.size % 4) % 4
        return pack(60 + sig.size + pad + hasTree * 88) {
            putInt(0)
            putInt(sig.size)
            putInt(hasTree)
            putLong(dataSize)
            position(52)
            putInt(hasTree)
            putInt(60 + sig.size + pad)
            put(sig)
            position(60 + sig.size + pad)
            if (hasTree > 0) {
                putInt(1)
                putInt(80)
                putLong(tree.size.toLong())
                putLong(treeOffsetInHap)
                put(rootHash.copyOf(64))
            }
        }
    }

    private fun buildCodeSignBlock(
        keys: SigningKeys,
        ownerId: String,
        blockOffsetInHap: Long,
        hapCodeTree: FsVerityTree,
        nativeLibs: List<Pair<String, FsVerityTree>>,
    ): ByteArray {
        val headerSize = 32 + 3 * 12
        val alignGap = ((4096L - (blockOffsetInHap + headerSize) % 4096L) % 4096L).toInt()
        val (treeBytes, rootHash) = hapCodeTree.finish()
        val hapInfo = le32(0xc1b5cc66.toInt()) + buildFileSigEntry(
            keys,
            ownerId,
            hapCodeTree.totalSize,
            treeBytes,
            rootHash,
            blockOffsetInHap + headerSize + alignGap,
        )

        val names = nativeLibs.map { it.first.toByteArray(Charsets.UTF_8) }
        val libInfos = nativeLibs.map { (_, t) ->
            val (lt, lr) = t.finish()
            buildFileSigEntry(keys, ownerId, t.totalSize, lt, lr, 0L)
        }
        val namesLen = names.sumOf { it.size }
        val nameTableBase = 12 + 16 * names.size
        val infoTableBase = nameTableBase + ((namesLen + 3) / 4) * 4
        var nameOff = nameTableBase
        var infoOff = infoTableBase
        val nativeSection = pack(infoTableBase + libInfos.sumOf { it.size }) {
            putInt(0x0ed2e720)
            putInt(capacity())
            putInt(names.size)
            for (i in names.indices) {
                putInt(nameOff)
                putInt(names[i].size)
                putInt(infoOff)
                putInt(libInfos[i].size)
                nameOff += names[i].size
                infoOff += libInfos[i].size
            }
            names.forEach { put(it) }
            position(infoTableBase)
            libInfos.forEach { put(it) }
        }

        val sectionsStart = headerSize + alignGap + treeBytes.size
        return pack(sectionsStart + 64 + hapInfo.size + nativeSection.size) {
            putLong(-0x1fb93739ac760333L) // code sign magic
            putInt(1)
            putInt(capacity())
            putInt(3)
            putInt(if (names.isEmpty()) 1 else 3)
            position(32)
            var p = sectionsStart
            for ((idx, sz) in listOf(64, hapInfo.size, nativeSection.size).withIndex()) {
                putInt(idx + 1)
                putInt(p)
                putInt(sz)
                p += sz
            }
            position(headerSize + alignGap)
            put(treeBytes)
            // fs-verity info segment (64 bytes)
            putInt(0x1e3831ab)
            put(1)
            put(1)
            put(12)
            position(sectionsStart + 64)
            put(hapInfo)
            put(nativeSection)
        }
    }

    /**
     * 对 .hap 重新按页对齐打包并附加 HAP v3 + fs-verity 代码签名块，输出到 [outputHap]。
     */
    fun signHap(
        inputHap: File,
        outputHap: File,
        keys: SigningKeys,
        extraPermissions: Collection<String> = emptyList(),
        onProgress: (Float) -> Unit = {},
    ): HapMetadata {
        val meta = HapParser.parse(inputHap)
        val mergedPerms = (meta.permissions + extraPermissions).distinct()

        ZipReader(inputHap).use { zip ->
            outputHap.delete()
            RandomAccessFile(outputHap, "rw").use { out ->
                val ordered = zip.entries.sortedBy {
                    when {
                        it.isCodeEntry -> 0
                        it.method == ZipReader.METHOD_STORED -> 1
                        else -> 2
                    }
                }
                val totalPacked = ordered.sumOf { it.compressedSize }.coerceAtLeast(1L)
                val copyBuf = ByteArray(1 shl 18)
                var cursor = 0L
                var inCodePrefix = true
                var codeRegionEnd = 0L

                val cdStream = ByteArrayOutputStream()
                RandomAccessFile(inputHap, "r").use { src ->
                    for (entry in ordered) {
                        val forcePageAlign = entry.isCodeEntry || inCodePrefix
                        if (!entry.isCodeEntry) inCodePrefix = false
                        val step = when {
                            forcePageAlign -> 4096L
                            entry.method == ZipReader.METHOD_STORED &&
                                entry.compressedSize >= (1L shl 20) &&
                                entry.name.startsWith("resources/resfile/") -> 4096L
                            entry.method == ZipReader.METHOD_STORED -> 4L
                            else -> 1L
                        }
                        val pad = ((step - (cursor + 30 + entry.nameBytes.size) % step) % step).toInt()
                        val cdHdr = entry.cdHeader.copyOf()
                        val cdBuf = ZipReader.le(cdHdr)
                        cdBuf.putShort(8, (cdBuf.getShort(8).toInt() and 8.inv()).toShort())
                        cdBuf.putShort(30, 0)
                        cdBuf.putShort(32, 0)
                        cdBuf.putInt(42, cursor.toInt())

                        val localHdr = pack(30 + entry.nameBytes.size + pad) {
                            putInt(0x04034b50)
                            put(cdHdr, 6, 22)
                            putShort(entry.nameBytes.size.toShort())
                            putShort(pad.toShort())
                            put(entry.nameBytes)
                        }
                        out.write(localHdr)
                        cursor += localHdr.size
                        if (forcePageAlign && !entry.isCodeEntry && cursor - localHdr.size > 0L) {
                            codeRegionEnd = cursor - localHdr.size
                        }

                        src.seek(entry.dataOffset)
                        var left = entry.compressedSize
                        while (left > 0) {
                            val n = src.read(copyBuf, 0, minOf(copyBuf.size.toLong(), left).toInt())
                            if (n < 0) throw EOFException("源文件读取截断: $inputHap")
                            out.write(copyBuf, 0, n)
                            left -= n
                            cursor += n
                            onProgress((cursor.toFloat() / totalPacked) * 0.7f)
                        }
                        if (cursor > 0xf0000000L) throw IOException("HAP 体积超过 3.75 GB 上限")
                        cdStream.write(cdHdr)
                        cdStream.write(entry.nameBytes)
                    }
                }

                // 若全部条目均非代码段，保证 codeRegionEnd 仍按 4 KB 对齐
                if (inCodePrefix) {
                    val tailPad = ((4096L - cursor % 4096L) % 4096L).toInt()
                    if (tailPad > 0) {
                        out.write(ByteArray(tailPad))
                        cursor += tailPad
                    }
                    codeRegionEnd = cursor
                } else if (codeRegionEnd == 0L) {
                    // 没有任何代码条目（纯资源/纯配置包）
                    codeRegionEnd = 0L
                }

                val cdBytes = cdStream.toByteArray()
                fun buildEocd(cdOffset: Long): ByteArray = pack(22) {
                    putInt(0x06054b50)
                    putShort(0)
                    putShort(0)
                    putShort(ordered.size.toShort())
                    putShort(ordered.size.toShort())
                    putInt(cdBytes.size)
                    putInt(cdOffset.toInt())
                    putShort(0)
                }

                // 1. 计算 HAP 代码区 4 KB fs-verity 树
                val mb = ByteArray(1 shl 20)
                val codeTree = FsVerityTree()
                out.seek(0)
                var codeLeft = codeRegionEnd
                while (codeLeft > 0) {
                    val n = minOf(mb.size.toLong(), codeLeft).toInt()
                    out.readFully(mb, 0, n)
                    codeTree.write(mb, 0, n)
                    codeLeft -= n
                }

                // 2. 计算包内所有原生库（libs/*、*.an）的独立 fs-verity 摘要
                val nativeLibs = ordered
                    .filter { (it.name.startsWith("libs/") || it.name.endsWith(".an")) && !it.name.endsWith("/") }
                    .map { entry ->
                        val t = FsVerityTree()
                        zip.streamEntry(entry) { chunk, n -> t.write(chunk, 0, n) }
                        entry.name to t
                    }

                val ownerId = appIdentifier(keys, meta.bundleName)
                val profileSig = pkcs7Sign(keys, buildProfileJson(keys, meta.bundleName, mergedPerms))
                val codeSignRaw = buildCodeSignBlock(keys, ownerId, cursor + 48L, codeTree, nativeLibs)
                val propertyBlock = pack(12 + codeSignRaw.size) {
                    putInt(0x30000001)
                    putInt(codeSignRaw.size)
                    putInt((cursor + 48L).toInt())
                    put(codeSignRaw)
                }

                // 3. 计算 HAP 整包 1 MB 分块摘要（ZIP 内容 + CD + 指向原偏移的 EOCD）
                val chunkHashes = ByteArrayOutputStream()
                var chunkCount = 0
                val md = MessageDigest.getInstance("SHA-256")
                fun hashChunk(buf: ByteArray, off: Int, len: Int) {
                    md.update(0xa5.toByte())
                    md.update(le32(len))
                    md.update(buf, off, len)
                    chunkHashes.write(md.digest())
                    chunkCount++
                }
                fun hashAll(buf: ByteArray) {
                    var p = 0
                    while (p < buf.size) {
                        val n = minOf(1 shl 20, buf.size - p)
                        hashChunk(buf, p, n)
                        p += n
                    }
                }

                out.seek(0)
                var left = cursor
                while (left > 0) {
                    val n = minOf(mb.size.toLong(), left).toInt()
                    out.readFully(mb, 0, n)
                    hashChunk(mb, 0, n)
                    left -= n
                    onProgress(0.7f + 0.3f * ((cursor - left).toFloat() / cursor.coerceAtLeast(1L)))
                }
                hashAll(cdBytes)
                hashAll(buildEocd(cursor))

                val finalDigest = sha256(
                    byteArrayOf(0x5a),
                    le32(chunkCount),
                    chunkHashes.toByteArray(),
                    propertyBlock,
                    profileSig,
                )
                val wholeSig = pkcs7Sign(keys, le32(2, 1, 40, 0x201, 32) + finalDigest)

                val subHeadersLen = 36
                val signPayload = le32(
                    0x20000003, propertyBlock.size, subHeadersLen,
                    0x20000002, profileSig.size, subHeadersLen + propertyBlock.size,
                    0x20000000, wholeSig.size, subHeadersLen + propertyBlock.size + profileSig.size,
                ) + propertyBlock + profileSig + wholeSig
                val totalSignBlockSize = signPayload.size + 32

                out.seek(cursor)
                out.write(signPayload)
                out.write(
                    pack(32) {
                        putInt(3) // block count
                        putLong(totalSignBlockSize.toLong())
                        put(MAGIC_V3)
                        putInt(3) // HAP sign version 3
                    },
                )
                out.write(cdBytes)
                out.write(buildEocd(cursor + totalSignBlockSize))
            }
        }
        return meta.copy(isSigned = true)
    }
}
