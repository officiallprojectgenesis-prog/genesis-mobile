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

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        _binding = FragmentGenesisHomeBinding.bind(view)
        prefs = PreferencesManager(requireContext())

        binding.editNickname.setText(prefs.displayNick.ifEmpty { prefs.username })
        binding.editNickname.setOnEditorActionListener { _, actionId, _ ->
            if (actionId == EditorInfo.IME_ACTION_DONE) {
                attemptPlay()
                true
            } else false
        }
        binding.btnPlay.setOnClickListener { attemptPlay() }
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
        viewLifecycleOwner.lifecycleScope.launch {
            val ready = withContext(Dispatchers.IO) {
                EngineHostActivity.findReadyGameDirectory(
                    requireContext().applicationContext,
                    NativeAssetBridge(requireContext().applicationContext)
                ) != null
            }
            val b = _binding ?: return@launch
            b.tvAssetsStatus.text = if (ready) {
                "თამაშის ფაილები მზადაა"
            } else {
                "პირველ გაშვებამდე სინქრონიზაცია საჭიროა (პარამეტრები)"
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
