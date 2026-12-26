package com.saonline.neonlauncher.ui

import android.os.Bundle
import android.view.View
import android.view.inputmethod.EditorInfo
import android.widget.Toast
import androidx.fragment.app.Fragment
import androidx.lifecycle.lifecycleScope
import com.saonline.neonlauncher.BuildConfig
import com.saonline.neonlauncher.R
import com.saonline.neonlauncher.databinding.FragmentGenesisHomeBinding
import com.saonline.neonlauncher.game.EngineHostActivity
import com.saonline.neonlauncher.network.ServerQuery
import com.saonline.neonlauncher.utils.NativeAssetBridge
import com.saonline.neonlauncher.utils.PreferencesManager
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

class GenesisHomeFragment : Fragment(R.layout.fragment_genesis_home) {

    private var _binding: FragmentGenesisHomeBinding? = null
    private val binding get() = requireNotNull(_binding)
    private lateinit var prefs: PreferencesManager
    private var syncingAssets = false
    private var assetsReady = false

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        _binding = FragmentGenesisHomeBinding.bind(view)
        prefs = PreferencesManager(requireContext())

        val savedNick = prefs.displayNick.ifEmpty {
            prefs.username.takeUnless { it == BuildConfig.DEFAULT_PLAYER_NICK || it == "Player" }.orEmpty()
        }
        binding.editNickname.setText(savedNick)
        binding.editNickname.setOnEditorActionListener { _, actionId, _ ->
            if (actionId == EditorInfo.IME_ACTION_DONE) {
                attemptPlay()
                true
            } else false
        }
        binding.btnPlay.setOnClickListener { attemptPlay() }
        binding.statusPill.setOnClickListener { refreshServerStatus() }
    }

    override fun onResume() {
        super.onResume()
        refreshAssetStatus()
        refreshServerStatus()
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    private fun refreshAssetStatus() {
        if (syncingAssets) return
        viewLifecycleOwner.lifecycleScope.launch {
            val ready = withContext(Dispatchers.IO) {
                EngineHostActivity.findReadyGameDirectory(
                    requireContext().applicationContext,
                    NativeAssetBridge(requireContext().applicationContext)
                ) != null
            }
            val b = _binding ?: return@launch
            assetsReady = ready
            if (ready) {
                b.progressAssets.visibility = View.VISIBLE
                b.progressAssets.isIndeterminate = false
                b.progressAssets.progress = 100
                b.btnPlay.isEnabled = true
                b.btnPlay.text = "თამაშის გაშვება"
                b.tvAssetsStatus.text = "თამაშის ფაილები მზადაა"
                b.tvAssetsPercent.text = "100%"
            } else {
                startAssetSync()
            }
        }
    }

    private fun startAssetSync() {
        if (syncingAssets) return
        val b = _binding ?: return
        syncingAssets = true
        b.btnPlay.isEnabled = false
        b.btnPlay.text = "ფაილები იტვირთება..."
        b.progressAssets.visibility = View.VISIBLE
        b.progressAssets.isIndeterminate = true
        b.tvAssetsStatus.text = "თამაშის ფაილების შემოწმება..."
        b.tvAssetsPercent.text = "..."

        val bridge = NativeAssetBridge(requireContext().applicationContext)
        viewLifecycleOwner.lifecycleScope.launch {
            var syncFailed = false
            try {
                bridge.syncAssets().collect { state ->
                    val current = _binding ?: return@collect
                    when (state) {
                        NativeAssetBridge.DownloadState.FetchingManifest -> {
                            current.progressAssets.isIndeterminate = true
                            current.tvAssetsStatus.text = "ფაილების სიის შემოწმება..."
                            current.tvAssetsPercent.text = "..."
                        }
                        is NativeAssetBridge.DownloadState.Verifying -> {
                            val pct = if (state.total > 0) state.current * 100 / state.total else null
                            if (pct == null) {
                                current.progressAssets.isIndeterminate = true
                                current.tvAssetsPercent.text = "..."
                            } else {
                                current.progressAssets.isIndeterminate = false
                                current.progressAssets.progress = pct
                                current.tvAssetsPercent.text = "$pct%"
                            }
                            current.tvAssetsStatus.text = "ფაილების შემოწმება (${state.current}/${state.total})..."
                        }
                        is NativeAssetBridge.DownloadState.Syncing -> {
                            current.progressAssets.isIndeterminate = false
                            current.progressAssets.progress = state.percent
                            current.tvAssetsPercent.text = "${state.percent}%"
                            current.tvAssetsStatus.text =
                                "თამაშის ფაილების გადმოწერა (${state.current}/${state.total})"
                        }
                        is NativeAssetBridge.DownloadState.Complete -> {
                            assetsReady = true
                            current.progressAssets.isIndeterminate = false
                            current.progressAssets.progress = 100
                            current.tvAssetsPercent.text = "100%"
                            current.tvAssetsStatus.text = "თამაშის ფაილები მზადაა (${state.fileCount})"
                        }
                        is NativeAssetBridge.DownloadState.Error -> {
                            syncFailed = true
                            assetsReady = false
                            current.progressAssets.isIndeterminate = false
                            current.progressAssets.progress = 0
                            current.tvAssetsPercent.text = "0%"
                            current.tvAssetsStatus.text =
                                "ფაილების ჩამოტვირთვა ვერ მოხერხდა (${state.detail ?: state.reason.name})"
                        }
                    }
                }
            } finally {
                syncingAssets = false
                _binding?.let { current ->
                    current.btnPlay.isEnabled = true
                    current.btnPlay.text = if (assetsReady && !syncFailed) {
                        "თამაშის გაშვება"
                    } else {
                        "ფაილების ჩამოტვირთვა"
                    }
                }
            }
        }
    }

    private fun refreshServerStatus() {
        val b = _binding ?: return
        b.tvServerStatus.text = "სტატუსის შემოწმება..."
        viewLifecycleOwner.lifecycleScope.launch {
            val result = ServerQuery.query(BuildConfig.DEFAULT_SERVER_IP, BuildConfig.DEFAULT_ASE_PORT)
            val current = _binding ?: return@launch
            current.tvServerStatus.text = if (result != null) {
                "ონლაინ · ${result.players}/${result.maxPlayers} მოთამაშე · ${result.pingMs} ms"
            } else {
                "Project : Genesis · მზადაა"
            }
        }
    }

    private fun attemptPlay() {
        if (!assetsReady) {
            startAssetSync()
            return
        }
        val rawNick = binding.editNickname.text?.toString().orEmpty().trim()
        when (NicknameRules.check(rawNick)) {
            NicknameRules.Result.EMPTY -> {
                Toast.makeText(requireContext(), "შეიყვანეთ სახელი და გვარი", Toast.LENGTH_SHORT).show()
                return
            }
            NicknameRules.Result.TOO_LONG -> {
                Toast.makeText(requireContext(), "სახელი ძალიან გრძელია (მაქს. 64 ბაიტი)", Toast.LENGTH_SHORT).show()
                return
            }
            NicknameRules.Result.INVALID_FORMAT, NicknameRules.Result.RESERVED -> {
                Toast.makeText(requireContext(), "ფორმატი უნდა იყოს: სახელი.გვარი (მაგ: სა.ბა ან Saba.Beri)", Toast.LENGTH_LONG).show()
                return
            }
            NicknameRules.Result.OK -> Unit
        }
        val displayNick = NicknameRules.normalizeDisplay(rawNick)
        val asciiNick = NicknameRules.toAsciiTransportNick(displayNick)
        prefs.username = asciiNick
        prefs.displayNick = displayNick
        binding.editNickname.setText(displayNick)
        (activity as? MainActivity)?.launchLockedServer()
    }
}
