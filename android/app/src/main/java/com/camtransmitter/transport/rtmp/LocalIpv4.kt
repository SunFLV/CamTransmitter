package com.camtransmitter.transport.rtmp

import java.net.Inet4Address
import java.net.NetworkInterface

/**
 * 猜一个「PC 能连过来」的局域网 IPv4。
 *
 * 只用于界面显示地址，**不参与绑定**（服务器永远绑 0.0.0.0）。
 *
 * 优先级：`wlan*` 上的可路由地址 → 其它接口的 site-local。不能只取第一个 site-local：
 * 蜂窝网也经常是 `10.x`，先枚举到它的话，界面会给出一个 PC 根本连不上的地址，
 * 而 RTMP 其实工作得好好的 —— 那种「看起来配错了」最难排查。
 *
 * 不需要任何权限：`NetworkInterface` 枚举的是本机接口。
 */
object LocalIpv4 {

    fun firstWifiOrSiteLocal(): String? {
        val interfaces = try {
            NetworkInterface.getNetworkInterfaces()
        } catch (e: Exception) {
            return null
        } ?: return null

        var wifi: String? = null
        var fallback: String? = null

        for (ni in interfaces) {
            val up = try { ni.isUp } catch (e: Exception) { false }
            if (!up) continue
            val loopback = try { ni.isLoopback } catch (e: Exception) { true }
            if (loopback) continue

            val name = ni.name ?: ""
            for (addr in ni.inetAddresses) {
                if (addr !is Inet4Address) continue
                if (addr.isLoopbackAddress || addr.isLinkLocalAddress) continue
                val host = addr.hostAddress ?: continue
                if (name.startsWith("wlan")) {
                    if (wifi == null) wifi = host
                } else if (addr.isSiteLocalAddress && fallback == null) {
                    fallback = host
                }
            }
        }
        return wifi ?: fallback
    }
}
